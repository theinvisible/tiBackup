// Tests for tiBackupMailer: the password must not leave the machine unencrypted when
// STARTTLS was asked for, and no mail server may block a backup job for good.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <memory>

#include <unistd.h>

#include "mocksmtp.h"
#include "tibackupmailer.h"

namespace {

tiBackupMailer::Params params(int port, tiBackupMailer::Security sec)
{
    tiBackupMailer::Params p;
    p.server = "127.0.0.1";
    p.port = port;
    p.security = sec;
    p.from = "from@example.invalid";
    return p;
}

} // namespace

class MailerTest : public QObject
{
    Q_OBJECT
private slots:
    void refusedStartTlsSendsNoPassword()
    {
        MockSmtp smtp;
        QVERIFY(smtp.start());
        tiBackupMailer::Params p = params(smtp.port(), tiBackupMailer::Security::StartTls);
        p.auth = true;
        p.username = "user";
        p.password = "s3cret-pw";
        const tiBackupMailer::Result r = tiBackupMailer::send(p, "a@example.invalid", "s", "b");
        QVERIFY(!r.ok);
        QVERIFY2(r.message.contains("STARTTLS"), qPrintable(r.message));
        const QByteArray said = smtp.commands();
        QVERIFY(said.contains("STARTTLS"));
        QVERIFY2(!said.contains("AUTH") && !said.contains("MAIL FROM"), said);
        QVERIFY(!said.contains(QByteArray("s3cret-pw").toBase64()));
        QVERIFY(smtp.data().isEmpty());
    }

    void everyRecipientIsAddressed()
    {
        QCOMPARE(tiBackupMailer::splitRecipients(" a@x , b@y;c@z,, "), (QStringList{ "a@x", "b@y", "c@z" }));

        MockSmtp smtp;
        QVERIFY(smtp.start());
        const auto r = tiBackupMailer::send(params(smtp.port(), tiBackupMailer::Security::None),
                                            "a@example.invalid, b@example.invalid", "subj", "body");
        QVERIFY2(r.ok, qPrintable(r.message));
        QVERIFY(smtp.commands().contains("RCPT TO: <a@example.invalid>\r\n"));
        QVERIFY(smtp.commands().contains("RCPT TO: <b@example.invalid>\r\n"));
        QVERIFY(!tiBackupMailer::send(params(smtp.port(), tiBackupMailer::Security::None), " , ", "s", "b").ok);
    }

    void unreadableAttachmentIsAnError()
    {
        if(::geteuid() == 0)
            QSKIP("root can read everything");
        QTemporaryDir dir;
        const QString path = dir.filePath("x.log");
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.setPermissions({}); }
        MockSmtp smtp;
        QVERIFY(smtp.start());
        // Used to throw out of send(), which terminates the daemon.
        QVERIFY(!tiBackupMailer::send(params(smtp.port(), tiBackupMailer::Security::None),
                                      "a@example.invalid", "s", "b", { path }).ok);
    }

    // Takes one I/O timeout (30 s); all cases run at the same time.
    void silentServerDoesNotBlockForever()
    {
        struct Case { const char *name; MockSmtp::Mode mode; tiBackupMailer::Security sec; };
        const Case cases[] = {
            { "plain",              MockSmtp::Mode::Mute,              tiBackupMailer::Security::None },
            { "ssl",                MockSmtp::Mode::Mute,              tiBackupMailer::Security::Ssl },
            { "starttls",           MockSmtp::Mode::Mute,              tiBackupMailer::Security::StartTls },
            { "starttls handshake", MockSmtp::Mode::MuteAfterStartTls, tiBackupMailer::Security::StartTls },
        };
        struct Run { std::unique_ptr<MockSmtp> smtp; std::unique_ptr<QThread> thread; tiBackupMailer::Result res; qint64 ms = -1; };
        Run runs[4];
        for(int i = 0; i < 4; ++i)
        {
            Run &r = runs[i];
            r.smtp = std::make_unique<MockSmtp>(cases[i].mode);
            QVERIFY(r.smtp->start());
            const auto p = params(r.smtp->port(), cases[i].sec);
            r.thread.reset(QThread::create([&r, p] {
                QElapsedTimer t;
                t.start();
                r.res = tiBackupMailer::send(p, "a@example.invalid", "s", "b");
                r.ms = t.elapsed();
            }));
            r.thread->start();
        }
        QElapsedTimer t;
        t.start();
        for(int i = 0; i < 4; ++i)
        {
            const bool done = runs[i].thread->wait(QDeadlineTimer(qMax<qint64>(1, 75000 - t.elapsed())));
            if(!done)
                qFatal("%s: still blocked after 75 s", cases[i].name);   // cannot unwind a stuck thread
            qInfo("%s: %lld ms, %s", cases[i].name, runs[i].ms, qPrintable(runs[i].res.message));
            QVERIFY(!runs[i].res.ok);
        }
    }
};

QTEST_GUILESS_MAIN(MailerTest)

#include "tst_mailer.moc"
