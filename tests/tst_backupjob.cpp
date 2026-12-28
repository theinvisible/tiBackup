// Tests for a backup run as a whole: how it ends (ok / warning / failed), what the
// notification mail claims, how PBS backups are packed, and that neither a job nor a
// server entry can smuggle options into the tools that run as root.
//
// Needs no root and no disk. rsync, umount, vma and proxmox-backup-client are stand-ins
// (PATH points at a directory that holds nothing else), PBS and the mail server run
// inside this process, and /dev/pts or (in a private namespace) a tmpfs plays the drive.

#include <QCoreApplication>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QSslSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>
#include <QUrlQuery>

#include <memory>

#include <fcntl.h>
#include <sched.h>
#include <sys/mount.h>
#include <unistd.h>

#include "mocksmtp.h"
#include "pbsclient.h"
#include "sshclient.h"
#include "tibackuplib.h"
#include "ticonf.h"
#include "obj/tibackupjob.h"

namespace {

QTemporaryDir *g_tmp = nullptr;
QString tmpPath(const QString &name) { return g_tmp->filePath(name); }

void writeFile(const QString &path, const QByteArray &data, bool exec = false)
{
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
    if(exec)
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

QString readFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

// Become root of a private user + mount namespace, so that this test can mount and
// unmount without privileges and without the rest of the system noticing. /mnt is
// replaced by an empty directory of our own. Not available everywhere (containers).
bool g_ownMounts = false;

bool enterOwnMountNamespace()
{
    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    if(::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
        return false;
    const auto put = [](const char *path, const QByteArray &data) {
        const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
        const bool ok = fd >= 0 && ::write(fd, data.constData(), size_t(data.size())) == data.size();
        if(fd >= 0)
            ::close(fd);
        return ok;
    };
    return put("/proc/self/setgroups", "deny") &&
           put("/proc/self/uid_map", "0 " + QByteArray::number(uid) + " 1") &&
           put("/proc/self/gid_map", "0 " + QByteArray::number(gid) + " 1") &&
           ::mount("none", "/", nullptr, MS_REC | MS_PRIVATE, nullptr) == 0 &&
           ::mount("tibackup-test", "/mnt", "tmpfs", 0, nullptr) == 0;
}

// Just enough of the PBS API. Records what clients send.
class MockPbs : public QObject
{
public:
    QByteArray received;
    QHash<QString, QStringList> files;   // backup-id -> file names
    QSslCertificate cert;

    bool start()
    {
        const QString key = tmpPath("k.pem"), crt = tmpPath("c.pem");
        QProcess p;
        p.start("/usr/bin/openssl", { "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-keyout", key,
                                      "-out", crt, "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1" });
        if(!p.waitForFinished() || p.exitCode() != 0)
            return false;
        cert = QSslCertificate::fromPath(crt).value(0);
        QSslConfiguration conf = QSslConfiguration::defaultConfiguration();
        conf.setLocalCertificate(cert);
        conf.setPrivateKey(QSslKey(readFile(key).toLatin1(), QSsl::Rsa));
        m_server.setSslConfiguration(conf);
        connect(&m_server, &QTcpServer::pendingConnectionAvailable, this, [this] {
            while(QTcpSocket *s = m_server.nextPendingConnection())
            {
                auto buf = std::make_shared<QByteArray>();
                connect(s, &QTcpSocket::readyRead, this, [this, s, buf] { onData(s, *buf); });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                onData(s, *buf);
            }
        });
        return m_server.listen(QHostAddress::LocalHost);
    }
    int port() const { return m_server.serverPort(); }
    QString fingerprint() const { return pbsClient::fingerprintOf(cert); }

private:
    void onData(QTcpSocket *s, QByteArray &buf)
    {
        const QByteArray data = s->readAll();
        received += data;
        buf += data;
        const qsizetype end = buf.indexOf("\r\n\r\n");
        if(end < 0)
            return;
        const QByteArray head = buf.left(end).toLower();
        const qsizetype cl = head.indexOf("content-length:");
        const qsizetype len = cl < 0 ? 0 : head.mid(cl + 15).split('\r').value(0).trimmed().toLongLong();
        if(buf.size() < end + 4 + len)
            return;
        const QUrl url(QString::fromLatin1(buf.split(' ').value(1)));
        buf.clear();

        QJsonObject o;
        if(url.path().endsWith("/ticket"))
            o["data"] = QJsonObject{ { "ticket", "t" }, { "CSRFPreventionToken", "c" } };
        else
        {
            const QString id = QUrlQuery(url).queryItemValue("backup-id");
            const auto snapshot = [](qint64 t, const QStringList &names) {
                QJsonArray a;
                for(const QString &n : names)
                    a.append(QJsonObject{ { "filename", n } });
                return QJsonObject{ { "backup-time", t }, { "files", a } };
            };
            QJsonArray data;
            if(files.contains(id))
                data = { snapshot(1000, { "old.blob" }), snapshot(1766000000, files[id]), snapshot(2000, { "old.blob" }) };
            o["data"] = data;
        }
        const QByteArray body = QJsonDocument(o).toJson();
        s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                 QByteArray::number(body.size()) + "\r\n\r\n" + body);
    }

    QSslServer m_server;
};

} // namespace

class BackupJobTest : public QObject
{
    Q_OBJECT

    MockSmtp m_smtp;
    MockPbs  m_pbs;
    PBServer m_pbServer;

    static tiBackupJob makeJob(const QString &name)
    {
        tiBackupJob j;
        j.name = name;
        j.device = "test drive";
        j.partition_uuid = "TEST-UUID";
        j.delete_add_file_on_dest = j.start_backup_on_hotplug = j.save_log = j.compare_via_checksum = false;
        j.notify = true;
        j.notifyRecipients = "admin@example.invalid";
        j.intervalType = tiBackupJobInterval::NONE;
        j.intervalDay = 0;
        j.encLUKSType = tiBackupEncLUKS::NONE;
        j.pbs = j.ssh = false;
        j.umount_after_backup = false;
        return j;
    }
    static tiBackupResult run(tiBackupJob &job, const QString &dev = "devpts")
    {
        DeviceDiskPartition p;
        p.name = dev;
        p.uuid = "TEST-UUID";
        p.type = "ext4";
        return job.runBackup(&p);
    }
    static DeviceDiskPartition fakeDrive()
    {
        DeviceDiskPartition p;
        p.name = "/dev/tibfake";   // the mount stand-in turns this into a tmpfs
        p.uuid = "TEST-UUID";
        p.type = "ext4";
        return p;
    }
    QString calls() const { return readFile(tmpPath("calls")); }

    tiBackupJob pbsJob(const QString &name, const QString &group)
    {
        tiBackupJob j = makeJob(name);
        j.pbs = true;
        j.pbs_server_uuid = m_pbServer.uuid;
        j.pbs_server_storage = "ds";
        j.pbs_backup_ids = QStringList{ group };
        j.pbs_dest_folder = tmpPath("pbs dest");   // with a space on purpose
        return j;
    }
    static QStringList list(const QString &id)
    {
        return QDir(tmpPath("pbs dest/" + id)).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_smtp.start());
        QVERIFY(m_pbs.start());

        tiConfMain cfg;
        cfg.setValue("smtp/server", "127.0.0.1");
        cfg.setValue("smtp/port", m_smtp.port());
        cfg.setValue("smtp/security", "none");
        cfg.setValue("scripts/run_user", "no-such-user-tibackup");
        cfg.sync();
        writeFile(cfg.getValue("paths/scripts").toString() + "/hook.sh", "#!/bin/sh\n");

        m_pbServer.name = "mock";
        m_pbServer.host = "127.0.0.1";
        m_pbServer.port = m_pbs.port();
        m_pbServer.username = "root@pam";
        m_pbServer.password = "PBS-SECRET";
        m_pbServer.fingerprint = m_pbs.fingerprint();
        tiConfPBServers::instance()->saveItem(m_pbServer);

        const QString bin = tmpPath("bin");
        QVERIFY(QDir().mkpath(bin));
        const QByteArray log = "echo \"$(/usr/bin/basename $0)|$*\" >> '" + tmpPath("calls").toUtf8() + "'\n";
        // The exit code is taken from the source path: .../rc23
        writeFile(bin + "/rsync", "#!/bin/bash\n" + log +
                  "for a in \"$@\"; do case \"$a\" in */rc*) exit ${a##*/rc};;"
                  " /lazy*) /usr/bin/umount -l /mnt/TEST-UUID;; esac; done; exit 0\n", true);
        writeFile(bin + "/mount",  "#!/bin/bash\n" + log +
                  "[ \"$1\" = /dev/tibfake ] && exec /usr/bin/mount -t tmpfs \"$1\" \"$2\"\nexit 32\n", true);
        writeFile(bin + "/umount", "#!/bin/bash\n" + log + "[ \"$1\" = /dev/pts ] && exit 32\nexec /usr/bin/umount \"$1\"\n", true);
        writeFile(bin + "/proxmox-backup-client", "#!/bin/bash\n" + log + R"(
[[ "$2" == */103/* && "$3" == *.img ]] && { echo "simulated error"; exit 1; }
case "$3" in
  *.conf) echo "content of $3" > "$4";;
  *.pxar) /usr/bin/mkdir "$4"; /usr/bin/head -c 50000 /dev/urandom > "$4/data"
          [[ "$2" == */105/* ]] && /usr/bin/ln -s /tmp "$4/etc";;
  *)      /usr/bin/head -c 50000 /dev/urandom > "$4";;
esac
exit 0
)", true);
        writeFile(bin + "/vma", "#!/bin/bash\n" + log + R"(
/usr/bin/cat "$4" >> ')" + tmpPath("vmaconf").toUtf8() + R"('
/usr/bin/head -c 50000 /dev/urandom
[[ "$4" == */104/* ]] && { echo "simulated: disk full" >&2; exit 1; }
exit 0
)", true);
        for(const char *tool : { "tar", "zstd", "bash", "sh", "ssh-keygen" })
            QVERIFY(QFile::link(QString("/usr/bin/%1").arg(tool), bin + "/" + tool));
        qputenv("PATH", bin.toUtf8());

        m_pbs.files["101"] = QStringList{ "qemu-server.conf.blob", "drive-scsi0.img.fidx", "fw.conf.blob", "index.json.blob" };
        m_pbs.files["102"] = QStringList{ "pct.conf.blob", "fw.conf.blob", "root.mpxar.didx", "root.ppxar.didx", "catalog.pcat1.didx" };
        m_pbs.files["103"] = QStringList{ "qemu-server.conf.blob", "drive-scsi0.img.fidx" };
        m_pbs.files["104"] = m_pbs.files["103"];
        m_pbs.files["105"] = QStringList{ "pct.conf.blob", "root.pxar.didx" };
        m_pbs.files["106"] = QStringList{ "qemu-server.conf.blob", "../../evil.conf.blob", "drive-scsi0.img.fidx" };
        m_pbs.files["107"] = QStringList{ "pct.conf.blob", "index.json.blob" };
        m_pbs.files["108"] = QStringList{ "fw.conf.blob", "drive-scsi0.img.fidx" };
    }
    void init()
    {
        QFile::remove(tmpPath("calls"));
        QFile::remove(tmpPath("vmaconf"));
        m_smtp.clear();
        m_pbs.received.clear();
    }

    // ---- result of a run ----------------------------------------------------
    void rsyncResult_data()
    {
        QTest::addColumn<QStringList>("sources");
        QTest::addColumn<int>("result");
        QTest::addColumn<QString>("tag");
        QTest::newRow("ok")       << QStringList{ "/a", "/b" }          << int(tiBackupResult::Success) << "[OK]";
        QTest::newRow("vanished") << QStringList{ "/a", "/x/rc24" }     << int(tiBackupResult::Warning) << "[WARNING]";
        QTest::newRow("partial")  << QStringList{ "/a", "/x/rc23" }     << int(tiBackupResult::Failed)  << "[FAILED]";
        QTest::newRow("mixed")    << QStringList{ "/x/rc24", "/x/rc1" } << int(tiBackupResult::Failed)  << "[FAILED]";
    }
    void rsyncResult()
    {
        QFETCH(QStringList, sources);
        QFETCH(int, result);
        QFETCH(QString, tag);
        tiBackupJob j = makeJob("rsync");
        for(const QString &s : sources)
            j.backupdirs.insert(s, tmpPath("dst"));
        QCOMPARE(int(run(j)), result);
        QVERIFY2(m_smtp.data().contains("Subject: " + tag.toUtf8() + " Information for backupjob <rsync>"), m_smtp.data());
        QCOMPARE(calls().count("rsync|-a -- /"), 2);   // options end before the paths
    }
    void scriptProblemIsAWarning()
    {
        tiBackupJob j = makeJob("script");
        j.backupdirs.insert("/a", tmpPath("dst"));
        j.scriptBeforeBackup = "hook.sh";
        QCOMPARE(run(j), tiBackupResult::Warning);
        QVERIFY(m_smtp.data().contains("NOT run"));
    }
    void mailTellsWhetherTheDriveIsFree()
    {
        tiBackupJob j = makeJob("busy");
        j.umount_after_backup = true;
        QCOMPARE(run(j), tiBackupResult::Warning);
        QVERIFY(calls().contains("umount|/dev/pts"));
        QVERIFY(m_smtp.data().contains("Do NOT detach"));
        QVERIFY(!m_smtp.data().contains("can now detach"));

        m_smtp.clear();
        j.umount_after_backup = false;
        QCOMPARE(run(j), tiBackupResult::Success);
        QVERIFY(m_smtp.data().contains("stays mounted"));
    }
    void mountFailureIsReported()
    {
        tiBackupJob j = makeJob("nomount");
        j.backupdirs.insert("/a", "%MNTBACKUPDIR%/x");
        QCOMPARE(run(j, "/dev/tibackup-test-does-not-exist"), tiBackupResult::Failed);
        QVERIFY(m_smtp.data().contains("[FAILED]"));
        QVERIFY(m_smtp.data().contains("NOT executed"));
        QVERIFY(!calls().contains("rsync"));
    }
    // ---- with a drive that can really be mounted and unmounted ----------------
    void onlyTheLastJobReleasesTheDrive()
    {
        if(!g_ownMounts)
            QSKIP("no user namespaces available");
        tiBackupJob j = makeJob("first");
        j.umount_after_backup = true;
        j.backupdirs.insert("/a", "%MNTBACKUPDIR%/x");
        DeviceDiskPartition p = fakeDrive();
        tiBackupRunContext ctx;
        ctx.waitingJobs = [] { return QStringList{ "second", "third" }; };
        QCOMPARE(j.runBackup(&p, ctx), tiBackupResult::Success);
        QVERIFY2(m_smtp.text().contains("Do NOT detach drive test drive yet") && m_smtp.text().contains("second, third"), m_smtp.text());
        QVERIFY(!TiBackupLib().isMounted(&p));

        m_smtp.clear();
        QCOMPARE(j.runBackup(&p), tiBackupResult::Success);
        QVERIFY2(m_smtp.text().contains("You can now detach drive test drive."), m_smtp.text());
    }
    void nothingIsWrittenBesideTheDrive()
    {
        if(!g_ownMounts)
            QSKIP("no user namespaces available");
        tiBackupJob j = makeJob("lost");
        j.umount_after_backup = true;
        // Each rsync run ends with the drive being gone; the order is not defined.
        j.backupdirs.insert("/lazy1", "%MNTBACKUPDIR%/one");
        j.backupdirs.insert("/lazy2", "%MNTBACKUPDIR%/two");
        DeviceDiskPartition p = fakeDrive();
        QCOMPARE(j.runBackup(&p), tiBackupResult::Failed);
        QCOMPARE(calls().count("rsync|"), 1);
        QCOMPARE(QDir("/mnt/TEST-UUID").entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList());
        QVERIFY2(m_smtp.text().contains("unmounted or detached during the backup"), m_smtp.text());
        QVERIFY(!m_smtp.text().contains("can now detach"));
    }
    void drivePulledOutWhileWaiting()
    {
        tiBackupJob j = makeJob("late");
        j.partition_uuid = "00000000-no-such-partition";
        tiBackupRunContext ctx;
        ctx.waited = true;
        QCOMPARE(j.runBackup(ctx), tiBackupResult::Failed);
        QVERIFY(m_smtp.text().contains("[FAILED]") && m_smtp.text().contains("detached too early"));
    }
    void missingDriveSendsNoMail()
    {
        tiBackupJob j = makeJob("nodrive");
        j.partition_uuid = "00000000-no-such-partition";
        QCOMPARE(j.runBackup(), tiBackupResult::Failed);
        QVERIFY(m_smtp.data().isEmpty());
    }
    void undeliverableMailIsAWarning()
    {
        tiConfMain cfg;
        cfg.setValue("smtp/port", 1);
        cfg.sync();
        tiBackupJob j = makeJob("nomail");
        const tiBackupResult r = run(j);
        cfg.setValue("smtp/port", m_smtp.port());
        cfg.sync();
        QCOMPARE(r, tiBackupResult::Warning);
    }

    // ---- PBS ------------------------------------------------------------------
    void vmWithFirewallRules()
    {
        QVERIFY(QDir().mkpath(tmpPath("pbs dest/101")));
        writeFile(tmpPath("pbs dest/101/vzdump-qemu-101-2020_01_01-00_00_00.vma.zst"), "previous");
        tiBackupJob j = pbsJob("vm", "vm/101");
        QCOMPARE(run(j), tiBackupResult::Success);
        // Used to be the content of fw.conf, i.e. an archive that cannot be restored.
        QCOMPARE(readFile(tmpPath("vmaconf")), QStringLiteral("content of qemu-server.conf\n"));
        QVERIFY(calls().contains("/101/qemu-server.conf -c "));
        QVERIFY(calls().contains("/101/qemu-server.fw drive-scsi0="));
        // Only the new archive is left, no intermediate files.
        QCOMPARE(list("101"), QStringList{ "vzdump-qemu-101-2025_12_17-19_33_20.vma.zst" });
        QVERIFY(m_smtp.data().contains("PBS-Backup is okay"));
    }
    void ctWithSplitArchive()
    {
        tiBackupJob j = pbsJob("ct", "ct/102");
        QCOMPARE(run(j), tiBackupResult::Success);   // used to crash
        QCOMPARE(calls().count(" root.pxar "), 1);
        QCOMPARE(list("102"), QStringList{ "vzdump-lxc-102-2025_12_17-19_33_20.tar.zst" });

        QProcess tar;
        tar.start("/usr/bin/bash", { "-c", "/usr/bin/zstd -dc '" + tmpPath("pbs dest/102/") + "'*.zst | /usr/bin/tar -t" });
        QVERIFY(tar.waitForFinished());
        const QByteArray names = tar.readAllStandardOutput();
        QVERIFY2(names.contains("./etc/vzdump/pct.conf\n") && names.contains("./etc/vzdump/pct.fw\n") && names.contains("./data\n"), names);
    }
    void failures_data()
    {
        QTest::addColumn<QString>("group");
        QTest::addColumn<QString>("inMail");
        QTest::newRow("download")      << "vm/103" << "Restoring drive-scsi0.img";
        QTest::newRow("packaging")     << "vm/104" << "disk full";
        QTest::newRow("etc symlink")   << "ct/105" << "symlink";
        QTest::newRow("evil name")     << "vm/106" << "invalid file name";
        QTest::newRow("no image")      << "ct/107" << "contains no disk image";
        QTest::newRow("no config")     << "vm/108" << "contains no qemu-server.conf";
        QTest::newRow("evil id")       << "vm/.."  << "Malformed";
    }
    void failures()
    {
        QFETCH(QString, group);
        QFETCH(QString, inMail);
        tiBackupJob j = pbsJob("pbsfail", group);
        QCOMPARE(run(j), tiBackupResult::Failed);
        const QByteArray mail = m_smtp.text();
        QVERIFY2(mail.contains("[FAILED]") && mail.contains(inMail.toUtf8()), mail);
        QVERIFY(!mail.contains("PBS-Backup is okay"));
        if(group != "vm/..")
            QCOMPARE(list(group.section('/', 1)), QStringList());   // nothing that looks like a backup
        QVERIFY(!QFile::exists(tmpPath("evil.conf")));
    }
    void missingPackagingTool()
    {
        QVERIFY(QFile::rename(tmpPath("bin/vma"), tmpPath("bin/vma.off")));
        tiBackupJob j = pbsJob("novma", "vm/101");
        const tiBackupResult r = run(j);
        QVERIFY(QFile::rename(tmpPath("bin/vma.off"), tmpPath("bin/vma")));
        QCOMPARE(r, tiBackupResult::Failed);
        QCOMPARE(list("101"), QStringList());
    }
    void guestWithoutBackups()
    {
        tiBackupJob j = pbsJob("none", "vm/999");
        QCOMPARE(run(j), tiBackupResult::Warning);
    }
    void wrongPinFailsTheJob()
    {
        PBServer other = m_pbServer;
        other.genNewUuid();
        other.fingerprint = QString("AA:").repeated(31) + "AA";
        tiConfPBServers::instance()->saveItem(other);
        tiBackupJob j = pbsJob("pin", "vm/101");
        j.pbs_server_uuid = other.uuid;
        QCOMPARE(run(j), tiBackupResult::Failed);
        QVERIFY(m_smtp.text().contains("different TLS certificate"));
        QVERIFY(m_pbs.received.isEmpty());
    }

    // ---- nothing is sent to an unconfirmed PBS --------------------------------
    void pbsPassword_data()
    {
        QTest::addColumn<bool>("trustedCa");
        QTest::addColumn<bool>("capture");
        QTest::addColumn<int>("pin");   // 0 none, 1 wrong, 2 right
        for(const bool ca : { false, true })
            for(const bool capture : { false, true })
                for(int pin = 0; pin < 3; ++pin)
                    QTest::addRow("ca=%d capture=%d pin=%d", ca, capture, pin) << ca << capture << pin;
    }
    void pbsPassword()
    {
        QFETCH(bool, trustedCa);
        QFETCH(bool, capture);
        QFETCH(int, pin);
        const QSslConfiguration saved = QSslConfiguration::defaultConfiguration();
        if(trustedCa)
        {
            QSslConfiguration c = saved;
            c.setCaCertificates({ m_pbs.cert });
            QSslConfiguration::setDefaultConfiguration(c);
        }
        const std::unique_ptr<pbsClient> c(pbsClient::instanceUnique());
        c->setCaptureMode(capture);
        c->setExpectedFingerprint(pin == 0 ? QString() : pin == 1 ? QString("AA:").repeated(31) + "AA" : m_pbs.fingerprint());
        const HttpStatus::Code code = c->auth("127.0.0.1", m_pbs.port(), "root@pam", "PBS-SECRET");
        QTest::qWait(20);
        QSslConfiguration::setDefaultConfiguration(saved);

        QCOMPARE(code == HttpStatus::Code::OK, pin == 2);
        QCOMPARE(m_pbs.received.contains("PBS-SECRET"), pin == 2);
        QCOMPARE(m_pbs.received.isEmpty(), pin != 2);
        QCOMPARE(c->capturedFingerprint(), m_pbs.fingerprint());   // for the admin to compare
    }

    // ---- option injection -----------------------------------------------------
    void hostilePathsNeverReachRsync()
    {
        tiBackupJob j = makeJob("inject");
        for(const char *src : { "-esh -c 'touch /tmp/pwned'", "--rsh=x", "relative", "-oProxyCommand=x:/y", "", "host:/x" })
            j.backupdirs.insert(src, tmpPath("dst"));
        j.backupdirs.insert("/a", "h:/");
        j.backupdirs.insert("/b", "%MNTBACKUPDIR%evil");
        QCOMPARE(run(j), tiBackupResult::Failed);
        QVERIFY(!calls().contains("rsync"));

        QString err;
        QVERIFY(!j.isValid(&err));
        QVERIFY(!err.isEmpty());
        QVERIFY(tiBackupJob::isValidDestination("%MNTBACKUPDIR%"));
        QVERIFY(tiBackupJob::isValidDestination("%MNTBACKUPDIR%/a b"));
        QVERIFY(tiBackupJob::isValidRemoteSource("~/data"));
        QVERIFY(!tiBackupJob::isValidRemoteSource("-x"));
    }
    void sshServerFields()
    {
        SSHServer s;
        s.host = "backup.example.com";
        s.username = "root";
        QVERIFY(s.isValid());
        for(const char *u : { "DOMAIN\\user", "user@example.com", "a.b-c_d", "svc$" })
        {
            s.username = u;
            QVERIFY2(s.isValid(), u);
        }
        for(const char *u : { "", "-oProxyCommand=touch /tmp/x;#", "-l", "a b", "a\nb", "a'b", "a:b", "root\n" })
        {
            s.username = u;
            QVERIFY2(!s.isValid(), u);
        }
        s.username = "root";
        for(const char *h : { "10.0.0.1", "fe80::1%eth0", "::1", "my_host", "a-b.c" })
        {
            s.host = h;
            QVERIFY2(s.isValid(), h);
        }
        for(const char *h : { "", "-oProxyCommand=x", "a b", "a/b", "h\n", "$(id)" })
        {
            s.host = h;
            QVERIFY2(!s.isValid(), h);
        }
        s.host = "h";
        s.port = 0;      QVERIFY(!s.isValid());
        s.port = 70000;  QVERIFY(!s.isValid());
        s.port = 22;
        s.keyfile = "id_rsa"; QVERIFY(!s.isValid());
        s.keyfile = "/root/my key's"; QVERIFY(s.isValid());
        // A blank must not start a new ssh option, a quote not end the quoting.
        QVERIFY(sshClient::rshCommand(s, "/tmp/kh").endsWith(" '-i' '/root/my key''s'"));

        QCOMPARE(sshClient::rsyncRemote(s, "/x"), QStringLiteral("root@h:/x"));
        s.host = "::1";
        QCOMPARE(sshClient::rsyncRemote(s, "/x"), QStringLiteral("root@[::1]:/x"));
    }
    void hostKeys()
    {
        const QString ed = "h ssh-ed25519 AAAA1\n", ed2 = "h ssh-ed25519 AAAA2\n", rsa = "h ssh-rsa BBBB\n";
        QVERIFY(sshClient::hostKeysMatch(ed + rsa, rsa + ed));
        QVERIFY(sshClient::hostKeysMatch(ed, ed + rsa));
        QVERIFY(!sshClient::hostKeysMatch(ed + rsa, ed2 + rsa));
        QVERIFY(!sshClient::hostKeysMatch(ed, rsa));
        QVERIFY(!sshClient::hostKeysMatch(QString(), ed));

        QVERIFY(sshClient::validHostKey("[h]:2222 ssh-ed25519 AAAAC3Nza+/x=\n" + rsa));
        QVERIFY(!sshClient::validHostKey("@cert-authority * ssh-rsa BBBB"));
        QVERIFY(!sshClient::validHostKey("garbage"));
        QVERIFY(!sshClient::validHostKey(""));
    }

    // ---- helpers --------------------------------------------------------------
    void exitCodes()
    {
        TiBackupLib lib;
        QCOMPARE(lib.runCommandwithReturnCode("/usr/bin/sleep", QStringList{ "5" }, 200), 124);   // used to be 0
        QCOMPARE(lib.runCommandwithReturnCode("/usr/bin/sleep", QStringList{ "5" }, QByteArray("x"), 200), 124);
        QCOMPARE(lib.runCommandwithReturnCode("no-such-binary", QStringList(), 1000), 127);
        QCOMPARE(lib.runCommandwithReturnCode("/usr/bin/true", QStringList(), -1), 0);
        QCOMPARE(lib.runCommandwithReturnCode("sh", QStringList{ "-c", "exit 3" }, -1), 3);
        QVERIFY(lib.runCommandwithReturnCode("sh", QStringList{ "-c", "kill -9 $$" }, -1) != 0);
        QString out;
        QCOMPARE(lib.runCommandwithReturnCode("sh", QStringList{ "-c", "echo hi" }, -1, &out), 0);
        QCOMPARE(out, QStringLiteral("hi\n"));
    }
    void foreignLogDirKeepsItsMode()
    {
        const auto mode = [](const QString &p) { return int(QFile::permissions(p)) & 0x0077; };
        const QString foreign = tmpPath("foreign"), fresh = tmpPath("fresh");
        QVERIFY(QDir().mkpath(foreign));
        QVERIFY(QFile::setPermissions(foreign, QFile::Permissions(0x7755)));

        QString before;
        { tiConfMain c; before = c.getValue("paths/logs").toString(); c.setValue("paths/logs", foreign); c.sync(); }
        { tiConfMain c; }
        QCOMPARE(mode(foreign), 0x55);
        QCOMPARE(mode(foreign + "/backup_detail"), 0);
        { tiConfMain c; c.setValue("paths/logs", fresh); c.sync(); }
        { tiConfMain c; }
        QCOMPARE(mode(fresh), 0);
        { tiConfMain c; c.setValue("paths/logs", before); c.sync(); }
    }
};

int main(int argc, char *argv[])
{
    g_ownMounts = enterOwnMountNamespace();   // before any thread exists
    QTemporaryDir tmp;
    g_tmp = &tmp;
    qputenv("TIBACKUP_CONF", tmp.filePath("conf/main.conf").toLocal8Bit());
    QCoreApplication app(argc, argv);
    BackupJobTest t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_backupjob.moc"
