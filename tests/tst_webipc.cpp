/*
 *
tiBackup - A intelligent desktop/standalone backup system daemon

Copyright (C) 2014 Rene Hadler, rene@hadler.me, https://hadler.me

    This file is part of tiBackup.

    tiBackup is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    tiBackup is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with tiBackup.  If not, see <http://www.gnu.org/licenses/>.

*/

// Tests for the boundary between the unprivileged web process and the root daemon.
// The daemon must hold up against anything its peer sends, so most of this is about
// malformed or unauthorised input.

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QtConcurrent>
#include <QtEndian>

#include <memory>
#include <stdexcept>

#include "backupmanager.h"
#include "backupqueue.h"
#include "ipc/frame.h"
#include "ticonf.h"
#include "webserver/apidispatcher.h"
#include "webserver/auth/sessionstore.h"
#include "webserver/auth/setupcode.h"
#include "webserver/ipcserver.h"

using ipc::Frame;
using ipc::FrameReader;

namespace {

QByteArray prefix(quint32 h, quint32 b)
{
    QByteArray p(8, '\0');
    qToBigEndian<quint32>(h, p.data());
    qToBigEndian<quint32>(b, p.data() + 4);
    return p;
}

} // namespace

class FrameTest : public QObject
{
    Q_OBJECT
private slots:
    void roundTripByteWise()
    {
        const QByteArray body("\x00\xff raw \n bytes", 14);
        const QByteArray wire = ipc::encode({{"type", "a"}}, body) + ipc::encode({{"type", "b"}});

        FrameReader r(1024, 1024);
        QStringList types;
        Frame f;
        for(const char c : wire)
        {
            r.append(QByteArray(1, c));
            while(r.next(f) == FrameReader::Result::Ready)
            {
                types << f.header["type"].toString();
                QCOMPARE(f.body, types.size() == 1 ? body : QByteArray());
            }
        }
        QCOMPARE(types, QStringList({"a", "b"}));
    }

    // Must be refused on the announced size alone, before any payload is buffered.
    void oversized()
    {
        Frame f;
        FrameReader header(16, 16);
        header.append(prefix(17, 0));
        QCOMPARE(header.next(f), FrameReader::Result::Error);

        FrameReader body(16, 16);
        body.append(prefix(2, 0xFFFFFFFFu));
        QCOMPARE(body.next(f), FrameReader::Result::Error);
    }

    void garbageIsFinal()
    {
        Frame f;
        FrameReader r(1024, 1024);
        r.append(prefix(3, 0) + "[1]");   // valid JSON, but not an object
        QCOMPARE(r.next(f), FrameReader::Result::Error);
        r.append(ipc::encode({{"type", "a"}}));
        QCOMPARE(r.next(f), FrameReader::Result::Error);
    }
};

class DispatcherTest : public QObject
{
    Q_OBJECT
private:
    static ApiResponse text(const QString &s)
    {
        ApiResponse r;
        r.body = s.toUtf8();
        return r;
    }
    static ApiResponse call(ApiDispatcher &d, const QString &path, ApiMethod m = ApiMethod::Get)
    {
        ApiRequest req;
        req.method = m;
        req.path   = path;
        auto result = std::make_shared<std::optional<ApiResponse>>();
        d.dispatch(req, [result](const ApiResponse &r) { *result = r; });
        if(!QTest::qWaitFor([&]() { return result->has_value(); }, 5000))
            return text("TIMEOUT");
        return **result;
    }
private slots:
    void routing()
    {
        ApiDispatcher d;
        d.route("/api/health", []() { return text("health"); });
        d.route("/api/jobs/<arg>", ApiMethod::Get,
                [](const QString &a, const ApiRequest &) { return text("get " + a); });
        d.route("/api/jobs/<arg>", ApiMethod::Delete,
                [](const QString &a, const ApiRequest &) { return text("del " + a); });
        d.route("/api/x/<arg>/y/<arg>", ApiMethod::Get,
                [](const QString &a, const QString &b, const ApiRequest &) { return text(a + "+" + b); });

        QCOMPARE(call(d, "/api/health").body, "health");
        QCOMPARE(call(d, "/api/jobs/my%20job").body, "get my job");
        QCOMPARE(call(d, "/api/jobs/a", ApiMethod::Delete).body, "del a");
        QCOMPARE(call(d, "/api/x/1/y/2").body, "1+2");

        QCOMPARE(call(d, "/api/health", ApiMethod::Post).status, ApiStatus::MethodNotAllowed);
        QCOMPARE(call(d, "/api/nope").status, ApiStatus::NotFound);
        QCOMPARE(call(d, "/api/jobs/").status, ApiStatus::NotFound);        // empty argument
        QCOMPARE(call(d, "/api/jobs/a/b").status, ApiStatus::NotFound);
        QCOMPARE(call(d, "").status, ApiStatus::NotFound);
    }

    void encodedSeparatorsNeverMatch()
    {
        ApiDispatcher d;
        d.route("/api/jobs/<arg>", ApiMethod::Get,
                [](const QString &a, const ApiRequest &) { return text(a); });
        QCOMPARE(call(d, "/api/jobs/..%2F..%2Fetc").status, ApiStatus::NotFound);
        QCOMPARE(call(d, "/api/jobs/a%00b").status, ApiStatus::NotFound);
        QCOMPARE(call(d, "/api%2Fjobs/a").status, ApiStatus::NotFound);
    }

    void asyncHandlers()
    {
        ApiDispatcher d;
        d.route("/ok", ApiMethod::Get, [](const ApiRequest &) -> QFuture<ApiResponse> {
            return QtConcurrent::run([]() { return text("async"); });
        });
        d.route("/throws", ApiMethod::Get, [](const ApiRequest &) -> QFuture<ApiResponse> {
            return QtConcurrent::run([]() -> ApiResponse { throw std::runtime_error("x"); });
        });
        QCOMPARE(call(d, "/ok").body, "async");
        QCOMPARE(call(d, "/throws").status, ApiStatus::InternalServerError);
    }
};

class SessionTest : public QObject
{
    Q_OBJECT
private slots:
    // peek() must not count as activity: the live stream would otherwise keep an
    // abandoned session alive forever.
    void peekDoesNotExtend()
    {
        SessionStore s(2);
        const QString peeked = s.createSession();
        const QString used   = s.createSession();
        QVERIFY(s.peek(peeked));
        QVERIFY(!s.peek("unknown"));
        for(int i = 0; i < 4; ++i)
        {
            QTest::qWait(1000);
            s.peek(peeked);
            QVERIFY(s.validate(used));
        }
        QVERIFY(!s.peek(peeked));
        s.drop(used);
        QVERIFY(!s.peek(used));
    }
};

// Talks to a real IpcServer the way a (possibly compromised) web process would.
class IpcServerTest : public QObject
{
    Q_OBJECT
private:
    std::unique_ptr<IpcServer> m_server;
    backupManager *m_manager = nullptr;

    struct Conn
    {
        QLocalSocket sock;
        FrameReader  reader{ipc::kMaxResponseHeader, ipc::kMaxResponseBody};

        Conn()
        {
            sock.connectToServer(ipc::socketPath());
            sock.waitForConnected(2000);
        }
        Frame read()
        {
            Frame f;
            const bool got = QTest::qWaitFor([&]() {
                reader.append(sock.readAll());
                return reader.next(f) == FrameReader::Result::Ready;
            }, 5000);
            return got ? f : Frame{{{"type", "TIMEOUT"}}, {}};
        }
        Frame request(const QString &method, const QString &path, const QString &session = {},
                      const QString &csrf = {}, const QByteArray &body = {},
                      const QString &client = "192.0.2.1")
        {
            sock.write(ipc::encode({{"type", "request"}, {"id", 7}, {"method", method}, {"path", path},
                                    {"session", session}, {"csrf", csrf}, {"client", client}}, body));
            return read();
        }
        bool dropped()
        {
            return QTest::qWaitFor([&]() { return sock.state() == QLocalSocket::UnconnectedState; }, 5000);
        }
    };

private slots:
    void initTestCase()
    {
        m_server = std::make_unique<IpcServer>(m_manager = new backupManager(this));
        QVERIFY(m_server->isListening());
    }

    void hello()
    {
        Conn c;
        const Frame f = c.read();
        QCOMPARE(f.header["type"].toString(), "hello");
        QCOMPARE(f.header["protocol"].toInt(), ipc::kProtocolVersion);
        QVERIFY(f.header["web"].toObject()["port"].toInt() > 0);
        QCOMPARE(f.header["tls"].toObject()["enabled"].toBool(), false);
    }

    void authFlow()
    {
        Conn c;
        c.read();   // hello

        QCOMPARE(c.request("GET", "/api/health").header["status"].toInt(), 200);
        for(const char *p : {"/api/jobs", "/api/prefs", "/api/devices", "/api/browse", "/api/logs/main"})
            QCOMPARE(c.request("GET", p).header["status"].toInt(), 401);
        QCOMPARE(c.request("PUT", "/api/prefs").header["status"].toInt(), 401);
        QCOMPARE(c.request("PATCH", "/api/prefs").header["status"].toInt(), 405);

        // First-run setup: only with the code that root can read.
        tiConfMain cfg;
        const QString code = setupcode::pending(cfg);
        QVERIFY(!code.isEmpty());
        const auto trySetup = [&](const QString &with, const QString &client, const char *pw = "unit-test-pw") {
            return c.request("POST", "/api/setup", {}, {},
                             QJsonDocument(QJsonObject{{"password", pw}, {"code", with}}).toJson(), client);
        };
        const Frame status = c.request("GET", "/api/auth/status");
        QVERIFY(QJsonDocument::fromJson(status.body).object()["setupRequired"].toBool());
        QVERIFY(!status.body.contains(code.toUtf8()));
        const Frame noCode = c.request("POST", "/api/setup", {}, {}, "{\"password\":\"take-it-over\"}");
        QCOMPARE(noCode.header["status"].toInt(), 403);
        QVERIFY(noCode.body.contains("--setup-code") && !noCode.body.contains(code.toUtf8()));
        for(int i = 0; i < 6; ++i)
            QCOMPARE(trySetup(code, "192.0.2.9", "short").header["status"].toInt(), 400);   // not an attempt
        for(int i = 0; i < 5; ++i)
            QCOMPARE(trySetup("AAAA-BBBB-CCCC", "192.0.2.9").header["status"].toInt(), 403);
        QCOMPARE(trySetup(code, "192.0.2.9").header["status"].toInt(), 429);   // locked out, even with the code
        QCOMPARE(setupcode::pending(cfg), code);

        const Frame setup = trySetup(code.toLower().remove('-'), "192.0.2.1");
        QCOMPARE(setup.header["status"].toInt(), 200);
        const QJsonObject s = setup.header["session"].toObject();
        QCOMPARE(s["action"].toString(), "set");
        QCOMPARE(s["maxAge"].toInt(), 3600);
        const QString token = s["token"].toString();
        const QString csrf  = QJsonDocument::fromJson(setup.body).object()["csrf"].toString();
        QVERIFY(!token.isEmpty() && !csrf.isEmpty());

        QVERIFY(!QFile::exists(QFileInfo(qEnvironmentVariable("TIBACKUP_CONF")).absolutePath() + "/setup-code"));
        QCOMPARE(trySetup(code, "192.0.2.1").header["status"].toInt(), 403);
        // The lockout applies to the setup only.
        QCOMPARE(c.request("POST", "/api/auth/login", {}, {}, "{\"password\":\"unit-test-pw\"}", "192.0.2.9").header["status"].toInt(), 200);
        QCOMPARE(c.request("GET", "/api/jobs", token).header["status"].toInt(), 200);
        QCOMPARE(c.request("PUT", "/api/prefs", token).header["status"].toInt(), 403);          // no CSRF
        QCOMPARE(c.request("PUT", "/api/prefs", token, "nope", "{}").header["status"].toInt(), 403);
        QCOMPARE(c.request("PUT", "/api/prefs", token, csrf, "{}").header["status"].toInt(), 200);

        // Live events: only with a valid session, and they end with it.
        c.sock.write(ipc::encode({{"type", "subscribe"}, {"id", 20}, {"session", "forged"}}));
        QCOMPARE(c.read().header["ok"].toBool(), false);
        c.sock.write(ipc::encode({{"type", "subscribe"}, {"id", 21}, {"session", token}}));
        QCOMPARE(c.read().header["ok"].toBool(), true);

        appendLog("first");
        const Frame ev = c.read();
        QCOMPARE(ev.header["type"].toString(), "event");
        QCOMPARE(ev.header["ids"].toArray(), QJsonArray({21}));
        QVERIFY(ev.body.contains("first"));

        const Frame out = c.request("POST", "/api/auth/logout", token, csrf);
        QCOMPARE(out.header["session"].toObject()["action"].toString(), "clear");
        QCOMPARE(c.request("GET", "/api/jobs", token).header["status"].toInt(), 401);
        appendLog("second");
        QCOMPARE(c.read().header["type"].toString(), "unsubscribed");
    }

    // Values that ssh or rsync, both run by root, would take for an option.
    void hostileInputIsNotSaved()
    {
        Conn c;
        c.read();   // hello
        const Frame login = c.request("POST", "/api/auth/login", {}, {}, "{\"password\":\"unit-test-pw\"}");
        QCOMPARE(login.header["status"].toInt(), 200);
        const QString token = login.header["session"].toObject()["token"].toString();
        const QString csrf  = QJsonDocument::fromJson(login.body).object()["csrf"].toString();
        const auto status = [&](const QString &method, const QString &path, const QJsonObject &body) {
            return c.request(method, path, token, csrf, QJsonDocument(body).toJson()).header["status"].toInt();
        };
        const auto count = [&](const QString &path) {
            return QJsonDocument::fromJson(c.request("GET", path, token).body).array().size();
        };

        const auto ssh = [](const QString &host, const QString &user, const QString &hostkey = {}) {
            return QJsonObject{{"name", "s"}, {"host", host}, {"username", user}, {"port", 1}, {"hostkey", hostkey}};
        };
        for(const QString &path : {QStringLiteral("/api/ssh"), QStringLiteral("/api/ssh/test")})
        {
            QCOMPARE(status("POST", path, ssh("h", "-oProxyCommand=touch /tmp/pwned;#")), 400);
            QCOMPARE(status("POST", path, ssh("-oProxyCommand=x", "root")), 400);
            QCOMPARE(status("POST", path, ssh("h", "root", "@cert-authority * ssh-rsa AAAA")), 400);
        }
        QCOMPARE(count("/api/ssh"), 0);

        const auto job = [](const QString &src, const QString &dst) {
            return QJsonObject{{"name", "j"}, {"backupdirs", QJsonArray{QJsonObject{{"source", src}, {"dest", dst}}}}};
        };
        QCOMPARE(status("POST", "/api/jobs", job("-esh -c 'touch /tmp/pwned'", "h:/")), 400);
        QCOMPARE(status("POST", "/api/jobs", job("/srv", "h:/")), 400);
        QCOMPARE(count("/api/jobs"), 0);
        QCOMPARE(status("POST", "/api/jobs", job("/srv", "%MNTBACKUPDIR%/srv")), 200);
        QCOMPARE(status("PUT", "/api/jobs/j", job("--rsh=x", "%MNTBACKUPDIR%/srv")), 400);
        QCOMPARE(count("/api/jobs"), 1);

        // A rejected path must not take half of the request with it.
        QCOMPARE(status("PUT", "/api/prefs", {{"debug", true}, {"paths", QJsonObject{{"logs", "relative"}}}}), 400);
        QCOMPARE(QJsonDocument::fromJson(c.request("GET", "/api/prefs", token).body).object()["debug"].toBool(), false);

        // Testing a server never changes what is stored for it.
        const QString key = "h ssh-ed25519 AAAA";
        const Frame created = c.request("POST", "/api/ssh", token, csrf, QJsonDocument(ssh("127.0.0.1", "root", key)).toJson());
        QCOMPARE(created.header["status"].toInt(), 200);
        const QString uuid = QJsonDocument::fromJson(created.body).object()["uuid"].toString();
        const Frame test = c.request("POST", "/api/ssh/test", token, csrf,
                                     QJsonDocument(QJsonObject{{"uuid", uuid}, {"hostkey", "h ssh-ed25519 BBBB"}}).toJson());
        QCOMPARE(test.header["status"].toInt(), 200);
        QCOMPARE(QJsonDocument::fromJson(test.body).object()["state"].toString(), "error");   // nobody on port 1
        QCOMPARE(tiConfSSHServers::instance()->getItemByUuid(uuid)->hostkey, key);
    }

    // Jobs without a drive end at once, so occupy the partition in the queue directly.
    void waitingJobs()
    {
        BackupQueue *q = m_manager->findChild<BackupQueue *>();
        QVERIFY(q);
        q->add("blocker", "uuid-q", "");
        QVERIFY(q->takeNext());

        Conn c;
        c.read();   // hello
        const Frame login = c.request("POST", "/api/auth/login", {}, {}, "{\"password\":\"unit-test-pw\"}");
        const QString token = login.header["session"].toObject()["token"].toString();
        const QString csrf  = QJsonDocument::fromJson(login.body).object()["csrf"].toString();
        const auto call = [&](const QString &method, const QString &path, const QJsonObject &body = {}) {
            const Frame f = c.request(method, path, token, csrf, QJsonDocument(body).toJson());
            QJsonObject o = QJsonDocument::fromJson(f.body).object();
            o["http"] = f.header["status"];
            return o;
        };
        const auto job = [](const QString &name) {
            return QJsonObject{{"name", name}, {"partition_uuid", "uuid-q"}, {"backupdirs", QJsonArray()}};
        };
        for(const char *n : {"q1", "q2", "q3"})
            QCOMPARE(call("POST", "/api/jobs", job(n))["http"].toInt(), 200);

        const QJsonObject started = call("POST", "/api/jobs/q1/start");
        QVERIFY(started["started"].toBool() && started["queued"].toBool());
        QCOMPARE(call("GET", "/api/jobs/q1")["status"].toString(), "waiting");
        QCOMPARE(call("POST", "/api/jobs/q1/start")["started"].toBool(), false);
        QCOMPARE(call("PUT", "/api/jobs/q1", job("renamed"))["http"].toInt(), 409);
        QCOMPARE(call("PUT", "/api/jobs/q1", job("q1"))["http"].toInt(), 200);
        QCOMPARE(call("POST", "/api/devices/partition/uuid-q/umount")["http"].toInt(), 409);

        QCOMPARE(c.request("POST", "/api/jobs/q1/cancel", token).header["status"].toInt(), 403);   // no CSRF
        QCOMPARE(call("POST", "/api/jobs/q1/cancel")["http"].toInt(), 200);
        QCOMPARE(call("GET", "/api/jobs/q1")["status"].toString(), "standby");
        QCOMPARE(call("POST", "/api/jobs/q1/cancel")["http"].toInt(), 409);

        // A deleted job leaves the queue, the next one gets its turn.
        call("POST", "/api/jobs/q2/start");
        call("POST", "/api/jobs/q3/start");
        QCOMPARE(q->waitingBehind("blocker"), (QStringList{"q2", "q3"}));
        QCOMPARE(call("DELETE", "/api/jobs/q2")["http"].toInt(), 200);
        QCOMPARE(q->waitingBehind("blocker"), QStringList{"q3"});
        m_manager->onBackupResult("blocker", tiBackupResult::Success);
        QTRY_COMPARE(call("GET", "/api/jobs/q3")["status"].toString(), "failed");   // it ran, but there is no drive
        QVERIFY(!q->isBusy("uuid-q"));
    }

    void misbehavingPeersAreDropped()
    {
        const QList<QByteArray> bad{
            prefix(ipc::kMaxRequestHeader + 1, 0),
            prefix(2, ipc::kMaxRequestBody + 1),
            prefix(4, 0) + "nope",
            ipc::encode({{"type", "bogus"}}),
        };
        for(const QByteArray &b : bad)
        {
            Conn c;
            QCOMPARE(c.read().header["type"].toString(), "hello");
            c.sock.write(b);
            QVERIFY(c.dropped());
        }
        Conn ok;   // and the server is still fine
        QCOMPARE(ok.read().header["type"].toString(), "hello");
    }

    // Peer vanishes while an asynchronous handler is still running.
    void disconnectDuringRequest()
    {
        {
            Conn c;
            c.read();
            c.sock.write(ipc::encode({{"type", "request"}, {"id", 1}, {"method", "POST"},
                                      {"path", "/api/pbs/test"}, {"session", "x"}}));
            c.sock.waitForBytesWritten(1000);
        }
        QTest::qWait(200);
        Conn ok;
        QCOMPARE(ok.read().header["type"].toString(), "hello");
    }

    void secondDaemonDoesNotStealTheSocket()
    {
        IpcServer other(nullptr);
        QVERIFY(!other.isListening());
        Conn c;
        QCOMPARE(c.read().header["type"].toString(), "hello");
    }

    void cleanupTestCase() { m_server.reset(); }

private:
    static void appendLog(const QByteArray &line)
    {
        QFile f(QFileInfo(qEnvironmentVariable("TIBACKUP_CONF")).absolutePath() + "/logs/tibackup.log");
        QVERIFY(f.open(QIODevice::Append));
        f.write(line + "\n");
    }
};

int main(int argc, char *argv[])
{
    // Throwaway config tree and socket; must be set before anything reads them.
    static QTemporaryDir dir;
    qputenv("TIBACKUP_CONF", (dir.path() + "/main.conf").toLocal8Bit());
    qputenv("TIBACKUP_WEB_SOCKET", (dir.path() + "/web.sock").toLocal8Bit());

    QCoreApplication app(argc, argv);

    int status = 0;
    { FrameTest t;      status |= QTest::qExec(&t, argc, argv); }
    { DispatcherTest t; status |= QTest::qExec(&t, argc, argv); }
    { SessionTest t;    status |= QTest::qExec(&t, argc, argv); }
    { IpcServerTest t;  status |= QTest::qExec(&t, argc, argv); }
    return status;
}

#include "tst_webipc.moc"
