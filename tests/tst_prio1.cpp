/*
 * tiBackup - Prio-1 fix regression tests (QtTest).
 *
 * Covers the security/thread-safety fixes:
 *   - ticonf value-semantics + mutex (config UAF fix)
 *   - pbsClient TLS fingerprint helpers (PBS MITM fix)
 *   - passwordhash round-trip / upgrade detection
 *
 * Build with -DBUILD_TESTING=ON. Run under ASan/TSan for the concurrency case:
 *   cmake -B build -DBUILD_TESTING=ON -DCMAKE_CXX_FLAGS="-fsanitize=address" && ctest
 */

#include <QtTest>
#include <QTemporaryDir>
#include <QCoreApplication>

#include <atomic>
#include <thread>
#include <vector>

#include "ticonf.h"
#include "pbsclient.h"
#include "tibackupscheduler.h"
#include "obj/devicedisk.h"
#include "obj/pbserver.h"
#include "obj/tibackupjob.h"
#include "webserver/auth/passwordhash.h"
#include "webserver/auth/setupcode.h"

// ---------------------------------------------------------------------------
// Config store: value semantics + concurrency (the use-after-free fix).
// ---------------------------------------------------------------------------
class TiConfTest : public QObject
{
    Q_OBJECT
private slots:
    void valueSemantics()
    {
        PBServer s;
        s.name = "unit-test-pbs";
        s.host = "pbs.example.invalid";
        s.port = 8007;
        s.username = "tester@pbs";
        s.fingerprint = "AA:BB:CC";
        const QString uuid = s.uuid;   // ctor generated one

        tiConfPBServers::instance()->saveItem(s);

        std::optional<PBServer> got = tiConfPBServers::instance()->getItemByUuid(uuid);
        QVERIFY(got.has_value());
        QCOMPARE(got->name, QStringLiteral("unit-test-pbs"));
        QCOMPARE(got->host, QStringLiteral("pbs.example.invalid"));
        QCOMPARE(got->fingerprint, QStringLiteral("AA:BB:CC"));

        // The returned value is a copy: a concurrent re-read must not affect it.
        (void)tiConfPBServers::instance()->getItems();   // triggers readItems() (clears+refills)
        QCOMPARE(got->name, QStringLiteral("unit-test-pbs"));   // copy still intact

        QVERIFY(!tiConfPBServers::instance()->getItemByUuid("does-not-exist").has_value());

        tiConfPBServers::instance()->removeItemByUuid(uuid);
        QVERIFY(!tiConfPBServers::instance()->getItemByUuid(uuid).has_value());
    }

    // tiBackupJob save -> load roundtrip through the value-semantics config store.
    // Guards the QList<tiBackupJob> serialization in ticonf.cpp (incl. the
    // flattened ssh_targets and pbs_backup_ids arrays) that the UAF fix rewrote.
    void jobRoundTrip()
    {
        tiConfBackupJobs jobs;

        tiBackupJob j;
        j.name = "rt-job";
        j.device = "/dev/sdz";
        j.partition_uuid = "uuid-rt-1234";
        j.backupdirs.insert("/src/a", "%MNTBACKUPDIR%/a");
        j.delete_add_file_on_dest = false;
        j.start_backup_on_hotplug = true;
        j.save_log = true;
        j.compare_via_checksum = true;
        j.notify = false;
        j.intervalType = tiBackupJobInterval::DAILY;
        j.intervalTime = "03:30";
        j.intervalDay = 0;
        j.pbs = true;
        j.pbs_server_uuid = "pbs-uuid";
        j.pbs_server_storage = "backup-ds";
        j.pbs_backup_ids = QList<QString>{ "ct/100", "vm/101" };
        j.pbs_dest_folder = "%MNTBACKUPDIR%/pbs";
        j.ssh = true;
        tiBackupJobSSHTarget t;
        t.server_uuid = "ssh-uuid";
        t.backupdirs.insert("/remote/etc", "%MNTBACKUPDIR%/etc");
        j.ssh_targets.append(t);

        jobs.saveBackupJob(j);

        std::optional<tiBackupJob> got = jobs.getJobByName("rt-job");
        QVERIFY(got.has_value());
        QCOMPARE(got->device, QStringLiteral("/dev/sdz"));
        QCOMPARE(got->partition_uuid, QStringLiteral("uuid-rt-1234"));
        QVERIFY(got->start_backup_on_hotplug);
        QVERIFY(got->save_log);
        QVERIFY(got->compare_via_checksum);
        QCOMPARE(got->backupdirs.value("/src/a"), QStringLiteral("%MNTBACKUPDIR%/a"));
        QCOMPARE(got->intervalType, tiBackupJobInterval::DAILY);
        QCOMPARE(got->intervalTime, QStringLiteral("03:30"));
        QVERIFY(got->pbs);
        QCOMPARE(got->pbs_server_storage, QStringLiteral("backup-ds"));
        QCOMPARE(got->pbs_backup_ids.size(), 2);
        QVERIFY(got->pbs_backup_ids.contains("ct/100"));
        QVERIFY(got->pbs_backup_ids.contains("vm/101"));
        QVERIFY(got->ssh);
        QCOMPARE(got->ssh_targets.size(), 1);
        QCOMPARE(got->ssh_targets.at(0).server_uuid, QStringLiteral("ssh-uuid"));
        QCOMPARE(got->ssh_targets.at(0).backupdirs.value("/remote/etc"),
                 QStringLiteral("%MNTBACKUPDIR%/etc"));

        // delete rounds out the on-disk lifecycle.
        QVERIFY(jobs.removeJobByName("rt-job"));
        QVERIFY(!jobs.getJobByName("rt-job").has_value());
    }

    // A held copy stays valid while another thread churns the singleton's list.
    // Under ASan this proves the fix; before it, the held raw pointer dangled.
    void concurrentReadWrite()
    {
        std::vector<QString> uuids;
        for(int i = 0; i < 8; ++i)
        {
            PBServer s;
            s.name = QString("srv-%1").arg(i);
            s.host = QString("h%1.invalid").arg(i);
            uuids.push_back(s.uuid);
            tiConfPBServers::instance()->saveItem(s);
        }

        std::atomic<bool> stop{false};
        std::atomic<int> mismatches{0};

        std::thread reader([&]() {
            while(!stop.load())
            {
                for(const QString &u : uuids)
                {
                    std::optional<PBServer> v = tiConfPBServers::instance()->getItemByUuid(u);
                    if(v && !v->host.endsWith(".invalid"))
                        mismatches.fetch_add(1);   // torn/dangling read
                }
            }
        });
        std::thread writer([&]() {
            for(int n = 0; n < 200; ++n)
                (void)tiConfPBServers::instance()->getItems();   // repeated readItems()
        });

        writer.join();
        stop.store(true);
        reader.join();

        for(const QString &u : uuids)
            tiConfPBServers::instance()->removeItemByUuid(u);

        QCOMPARE(mismatches.load(), 0);
    }
};

// ---------------------------------------------------------------------------
// PBS TLS fingerprint helpers (pinning fix). Pure, no network.
// ---------------------------------------------------------------------------
class FingerprintTest : public QObject
{
    Q_OBJECT
private slots:
    void normalize()
    {
        QCOMPARE(pbsClient::normalizeFingerprint("ab:CD:ef"), QStringLiteral("ABCDEF"));
        QCOMPARE(pbsClient::normalizeFingerprint("  aa bb  "), QStringLiteral("AABB"));
        QCOMPARE(pbsClient::normalizeFingerprint(QString()), QString());
    }

    void matches()
    {
        QVERIFY(pbsClient::fingerprintMatches("ab:cd:ef", "AB:CD:EF"));
        QVERIFY(pbsClient::fingerprintMatches("ABCDEF", "ab:cd:ef"));
        QVERIFY(!pbsClient::fingerprintMatches("ab:cd:ef", "ab:cd:e0"));
        QVERIFY(!pbsClient::fingerprintMatches("", "ab:cd"));          // empty never matches
        QVERIFY(!pbsClient::fingerprintMatches("ab:cd", ""));
        QVERIFY(!pbsClient::fingerprintMatches("abcd", "abcdef"));     // length mismatch
    }
};

// ---------------------------------------------------------------------------
// Password hashing (PBKDF2 + legacy detection).
// ---------------------------------------------------------------------------
class PasswordHashTest : public QObject
{
    Q_OBJECT
private slots:
    void roundTrip()
    {
        const QByteArray salt = passwordhash::generateSalt();
        QVERIFY(!salt.isEmpty());
        const QString h = passwordhash::hash("correct horse battery", salt);
        QVERIFY(h.startsWith("pbkdf2_sha256$"));
        QVERIFY(passwordhash::verify("correct horse battery", salt, h));
        QVERIFY(!passwordhash::verify("wrong password", salt, h));
    }

    void upgradeDetection()
    {
        const QByteArray salt = passwordhash::generateSalt();
        const QString h = passwordhash::hash("pw", salt);
        QVERIFY(!passwordhash::needsUpgrade(h));               // already PBKDF2
        QVERIFY(passwordhash::needsUpgrade("deadbeefcafe"));   // bare legacy hex -> upgrade
    }
};

// ---------------------------------------------------------------------------
// PBS backup-id validation contract (Prio-2 Fix B). Mirrors validPbsBackupId()
// in webserver/apirouter.cpp, which is a file-local helper (not linkable here).
// The live endpoint is exercised end-to-end in test/e2e-prio2.py; this locks the
// accept/reject contract as a fast, root-free tripwire against regex mistakes.
// ---------------------------------------------------------------------------
class PbsBackupIdTest : public QObject
{
    Q_OBJECT
private:
    static bool valid(const QString &s)
    {
        static const QRegularExpression re(QStringLiteral("^(vm|ct|host)/[A-Za-z0-9._-]+$"));
        return re.match(s).hasMatch();
    }
private slots:
    void accepts()
    {
        QVERIFY(valid("vm/101"));
        QVERIFY(valid("ct/100"));
        QVERIFY(valid("host/srv1"));
        QVERIFY(valid("vm/1.2_3-4"));
    }
    void rejects()
    {
        QVERIFY(!valid(""));            // empty
        QVERIFY(!valid("vm"));          // no slash -> would crash the split() indexer
        QVERIFY(!valid("vm/"));         // empty id
        QVERIFY(!valid("/101"));        // empty type
        QVERIFY(!valid("kvm/1"));       // unknown type
        QVERIFY(!valid("VM/1"));        // wrong case
        QVERIFY(!valid("host/a/b"));    // extra slash (id may not contain '/')
        QVERIFY(!valid("vm/1;rm -rf")); // shell metacharacters / spaces
    }
};

// ---------------------------------------------------------------------------
// Scheduler decision (Prio-3 Fix A). Pure, wall-clock-free: strict-slot firing
// with a persisted last-run, so no double-fire and no resurrecting missed slots.
// ---------------------------------------------------------------------------
class SchedulerTest : public QObject
{
    Q_OBJECT
private:
    static tiBackupJob job(tiBackupJobInterval type, const QString &time, int day = 0)
    {
        tiBackupJob j;
        j.name = "sched";
        j.intervalType = type;
        j.intervalTime = time;
        j.intervalDay = day;
        return j;
    }
private slots:
    void daily()
    {
        const tiBackupJob j = job(tiBackupJobInterval::DAILY, "03:00");
        const QDateTime slot(QDate(2026, 7, 17), QTime(3, 0));

        QVERIFY(tiBackupScheduler::shouldRun(j, slot, 0));                    // exactly at slot
        QVERIFY(tiBackupScheduler::shouldRun(j, slot.addSecs(30), 0));        // within grace
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot.addSecs(-60), 0));      // before slot
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot.addSecs(300), 0));      // past grace -> missed, skip

        // Already fired this slot (last-run at/after the slot) -> no re-fire.
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot.addSecs(30), slot.toSecsSinceEpoch()));
        // Last run was for the PREVIOUS occurrence -> fire.
        QVERIFY(tiBackupScheduler::shouldRun(j, slot, slot.toSecsSinceEpoch() - 1));
    }

    void graceBoundary()
    {
        const tiBackupJob j = job(tiBackupJobInterval::DAILY, "03:00");
        const QDateTime slot(QDate(2026, 7, 17), QTime(3, 0));
        QVERIFY(tiBackupScheduler::shouldRun(j, slot.addSecs(tiBackupScheduler::defaultGraceSecs), 0));       // inclusive
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot.addSecs(tiBackupScheduler::defaultGraceSecs + 1), 0));  // one past
    }

    void weekly()
    {
        const QDate d(2026, 7, 17);
        const QDateTime slot(d, QTime(3, 0));
        const int today = d.dayOfWeek() - 1;                 // 0=Mon..6=Sun (as stored)

        tiBackupJob j = job(tiBackupJobInterval::WEEKLY, "03:00", today);
        QVERIFY(tiBackupScheduler::shouldRun(j, slot, 0));   // matching weekday

        j.intervalDay = (today + 1) % 7;                     // a different weekday -> no slot today
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot, 0));
    }

    void monthly()
    {
        const QDate d(2026, 7, 17);
        const QDateTime slot(d, QTime(3, 0));

        tiBackupJob j = job(tiBackupJobInterval::MONTHLY, "03:00", d.day());
        QVERIFY(tiBackupScheduler::shouldRun(j, slot, 0));   // matching day-of-month

        j.intervalDay = d.day() == 28 ? 27 : 28;             // a different day -> no slot today
        QVERIFY(!tiBackupScheduler::shouldRun(j, slot, 0));
    }

    void neverRuns()
    {
        const QDateTime slot(QDate(2026, 7, 17), QTime(3, 0));
        QVERIFY(!tiBackupScheduler::shouldRun(job(tiBackupJobInterval::NONE, "03:00"), slot, 0));   // NONE
        QVERIFY(!tiBackupScheduler::shouldRun(job(tiBackupJobInterval::DAILY, "nonsense"), slot, 0)); // bad time
        QVERIFY(!tiBackupScheduler::shouldRun(job(tiBackupJobInterval::DAILY, ""), slot, 0));         // empty time
    }
};

// ---------------------------------------------------------------------------
// One-time code for the first-run setup.
// ---------------------------------------------------------------------------
class SetupCodeTest : public QObject
{
    Q_OBJECT
private slots:
    void format()
    {
        static const QRegularExpression re("\\A[2-9A-HJKMNP-Z]{4}(-[2-9A-HJKMNP-Z]{4}){2}\\z");
        QSet<QString> codes;
        QSet<QChar> used;
        for(int i = 0; i < 500; ++i)
        {
            const QString c = setupcode::generate();
            QVERIFY2(re.match(c).hasMatch(), qPrintable(c));
            codes << c;
            for(const QChar ch : c)
                used << ch;
        }
        QCOMPARE(codes.size(), 500);
        QCOMPARE(used.size(), 31 + 1);   // whole alphabet + dash
    }
    void matching()
    {
        QVERIFY(setupcode::matches("K7QM-2XPD-9FHT", "K7QM-2XPD-9FHT"));
        QVERIFY(setupcode::matches(" k7qm2xpd 9fht\n", "K7QM-2XPD-9FHT"));
        QVERIFY(!setupcode::matches("K7QM-2XPD-9FHU", "K7QM-2XPD-9FHT"));
        QVERIFY(!setupcode::matches("K7QM", "K7QM-2XPD-9FHT"));
        for(const char *nothing : { "", "-", "  " })
            QVERIFY(!setupcode::matches(nothing, ""));
        QVERIFY(!setupcode::matches("", "K7QM-2XPD-9FHT"));
    }
    // The daemon and the package installation ask for the first code at the same time.
    void simultaneousCallers()
    {
        for(int round = 0; round < 50; ++round)
        {
            std::atomic<bool> go{false};
            QString got[4];
            std::vector<std::thread> threads;
            for(QString &g : got)
                threads.emplace_back([&go, &g] { tiConfMain cfg; while(!go) {} g = setupcode::ensure(cfg); });
            go = true;
            for(std::thread &t : threads)
                t.join();
            for(const QString &g : got)
                QVERIFY(!g.isEmpty() && g == got[0]);
            setupcode::clear();
        }
    }
    void lifecycle()
    {
        tiConfMain cfg;
        QVERIFY(setupcode::pending(cfg).isEmpty());
        const QString code = setupcode::ensure(cfg);
        QVERIFY(!code.isEmpty());
        { tiConfMain other; QCOMPARE(setupcode::ensure(other), code); }   // stable
        cfg.setValue("web/passhash", "x");
        QVERIFY(setupcode::pending(cfg).isEmpty());    // useless once a password is set
        QVERIFY(setupcode::ensure(cfg).isEmpty());
        setupcode::clear();
        cfg.setValue("web/passhash", "");
        QVERIFY(setupcode::pending(cfg).isEmpty());
        QVERIFY(setupcode::ensure(cfg) != code);       // a new setup gets a new code
        setupcode::clear();
        cfg.sync();
    }
};

// ---------------------------------------------------------------------------
// Partitions of a disk: numbering gaps, logical partitions, device names. blkid
// works on files as well, so the "disks" are small hand-made images.
// ---------------------------------------------------------------------------
class PartitionTest : public QObject
{
    Q_OBJECT

    struct Entry { int type; quint32 start; quint32 sectors; };

    static void putTable(QByteArray &img, qsizetype sector, const QList<Entry> &entries)
    {
        for(qsizetype i = 0; i < entries.size(); ++i)
        {
            char *e = img.data() + sector * 512 + 446 + i * 16;
            e[4] = char(entries[i].type);
            qToLittleEndian<quint32>(entries[i].start, e + 8);
            qToLittleEndian<quint32>(entries[i].sectors, e + 12);
        }
        img[sector * 512 + 510] = char(0x55);
        img[sector * 512 + 511] = char(0xAA);
    }
    static void write(const QString &path, const QByteArray &data)
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(data), data.size());
    }
    // Swap space is the simplest signature with a UUID; its last digits are `id`.
    static void writePartition(const QString &path, int id)
    {
        QByteArray d(64 * 1024, '\0');
        qToLittleEndian<quint32>(1, d.data() + 1024);    // version
        qToLittleEndian<quint32>(15, d.data() + 1028);   // last page
        d[1036 + 15] = char(id);
        d.replace(4086, 10, "SWAPSPACE2");
        write(path, d);
    }
    static QStringList found(const QString &disk)
    {
        DeviceDisk d;
        d.devname = disk;
        d.readPartitions();
        QStringList out;
        for(const DeviceDiskPartition &p : d.partitions)
            out << p.name.mid(disk.size()) + '=' + p.uuid.right(2) + '/' + p.type;
        return out;
    }
    static QByteArray image() { return QByteArray(200 * 512, '\0'); }

private slots:
    void gap()
    {
        QTemporaryDir dir;
        const QString disk = dir.filePath("disk");
        QByteArray img = image();
        putTable(img, 0, { { 0x83, 10, 20 }, { 0, 0, 0 }, { 0x83, 40, 20 } });
        write(disk, img);
        writePartition(disk + "1", 0x11);
        writePartition(disk + "3", 0x33);
        QCOMPARE(found(disk), (QStringList{ "1=11/swap", "3=33/swap" }));
    }
    void logical()
    {
        QTemporaryDir dir;
        const QString disk = dir.filePath("disk");
        QByteArray img = image();
        putTable(img, 0, { { 0x83, 10, 20 }, { 0x05, 40, 100 } });
        putTable(img, 40, { { 0x83, 5, 20 }, { 0x05, 50, 50 } });   // EBR: next one relative to 40
        putTable(img, 90, { { 0x83, 5, 20 } });
        write(disk, img);
        for(const int n : { 1, 2, 5, 6 })   // 2 is the extended one
            writePartition(disk + QString::number(n), n);
        QCOMPARE(found(disk), (QStringList{ "1=01/swap", "5=05/swap", "6=06/swap" }));
    }
    void diskNameEndsWithADigit()
    {
        QTemporaryDir dir;
        const QString disk = dir.filePath("disk0");
        QByteArray img = image();
        putTable(img, 0, { { 0x83, 10, 20 } });
        write(disk, img);
        writePartition(disk + "1", 0xBB);   // another disk: "disk01"
        writePartition(disk + "p1", 0x11);
        QCOMPARE(found(disk), QStringList{ "p1=11/swap" });
    }
    void unusualInput()
    {
        QTemporaryDir dir;
        // Used to overflow a buffer of 50 bytes.
        const QString deep = dir.filePath(QString(100, 'x'));
        QVERIFY(QDir().mkpath(deep));
        const QString disk = deep + "/disk";
        QByteArray img = image();
        putTable(img, 0, { { 0x83, 10, 20 }, { 0x83, 40, 20 } });
        write(disk, img);
        writePartition(disk + "2", 0x22);   // no device for number 1
        QCOMPARE(found(disk), QStringList{ "2=22/swap" });

        QCOMPARE(found(dir.filePath("missing")), QStringList());
        write(dir.filePath("empty"), image());
        QCOMPARE(found(dir.filePath("empty")), QStringList());
        DeviceDisk none;
        none.readPartitions();
        QVERIFY(none.partitions.isEmpty());
    }
};

int main(int argc, char *argv[])
{
    // Redirect the whole config tree into a throwaway dir BEFORE any tiConfMain
    // is constructed (the config singletons cache it on first use).
    static QTemporaryDir confDir;
    qputenv("TIBACKUP_CONF", (confDir.path() + "/main.conf").toLocal8Bit());

    QCoreApplication app(argc, argv);

    int status = 0;
    { TiConfTest t;        status |= QTest::qExec(&t, argc, argv); }
    { FingerprintTest t;   status |= QTest::qExec(&t, argc, argv); }
    { PasswordHashTest t;  status |= QTest::qExec(&t, argc, argv); }
    { PbsBackupIdTest t;   status |= QTest::qExec(&t, argc, argv); }
    { SchedulerTest t;     status |= QTest::qExec(&t, argc, argv); }
    { SetupCodeTest t;     status |= QTest::qExec(&t, argc, argv); }
    { PartitionTest t;     status |= QTest::qExec(&t, argc, argv); }
    return status;
}

#include "tst_prio1.moc"
