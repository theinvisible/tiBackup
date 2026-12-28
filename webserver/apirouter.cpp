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

#include "webserver/apirouter.h"

#include <QJsonObject>
#include <QJsonArray>
#include <QJsonDocument>
#include <QtConcurrent>   // run blocking PBS/SSH network calls off the main event loop
#include <QFuture>
#include <QUrlQuery>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QTextStream>
#include <QRegularExpression>

#include "config.h"
#include "ticonf.h"
#include "logging.h"
#include "tibackuplib.h"
#include "backupmanager.h"
#include "pbsclient.h"
#include "sshclient.h"
#include "tibackupmailer.h"
#include "obj/pbserver.h"
#include "obj/sshserver.h"
#include "webserver/apidispatcher.h"
#include "webserver/apitypes.h"
#include "webserver/jsonmap.h"
#include "webserver/auth/passwordhash.h"
#include "webserver/auth/sessionstore.h"
#include "webserver/auth/setupcode.h"

namespace {

using StatusCode = ApiStatus;
using Method     = ApiMethod;

constexpr int    kMaxLogTailBytes    = 256 * 1024;              // daemon log + live-tail delta
constexpr qint64 kMaxLogPreviewBytes = 2 * 1024 * 1024;        // initial run/rsync log view (2 MB)
constexpr qint64 kMaxLogFullBytes    = 64 * 1024 * 1024;       // "Load full log" safety ceiling (64 MB)

// Read a run/rsync log for the web viewer. Returns the text plus the file size and
// whether it was truncated. full=false gives a quick tail preview (kMaxLogPreviewBytes);
// full=true returns the whole file up to kMaxLogFullBytes. When the cap trims the head,
// the read is advanced to the next line boundary so it never starts mid-line.
struct LogView { QString text; qint64 size = 0; bool truncated = false; };
LogView readLogForView(QFile &f, bool full)
{
    LogView v;
    v.size = f.size();
    const qint64 cap = full ? kMaxLogFullBytes : kMaxLogPreviewBytes;
    if(v.size > cap)
    {
        f.seek(v.size - cap);
        f.readLine();          // drop the partial first line
        v.truncated = true;
    }
    v.text = QString::fromUtf8(f.readAll());
    return v;
}

// Names that are turned into "<dir>/<name>.conf" on disk (backup jobs). Reject
// anything with path separators or traversal so a crafted name can't escape its
// configured directory and write/delete arbitrary files as root.
bool validIdentifier(const QString &s)
{
    if(s.isEmpty() || s.size() > 128)
        return false;
    static const QRegularExpression re(QStringLiteral("\\A[A-Za-z0-9._-]+\\z"));
    if(!re.match(s).hasMatch())
        return false;
    return s != QLatin1String(".") && s != QLatin1String("..");
}

// PBS backup ids are "<type>/<id>" (e.g. vm/101, ct/100, host/srv1). They become
// path components and command arguments in the PBS packaging path, so constrain
// them to known types and safe characters and reject anything else at save time.
bool validPbsBackupId(const QString &s)
{
    static const QRegularExpression re(QStringLiteral("\\A(vm|ct|host)/[A-Za-z0-9_][A-Za-z0-9._-]*\\z"));
    return re.match(s).hasMatch();
}

// PBServer uuids (QUuid without braces) likewise become file names on disk.
bool validUuid(const QString &s)
{
    static const QRegularExpression re(QStringLiteral("\\A[0-9a-fA-F-]{8,64}\\z"));
    return re.match(s).hasMatch();
}

ApiResponse jsonResp(const QJsonObject &o, StatusCode status = StatusCode::Ok)
{
    ApiResponse resp;
    resp.body   = QJsonDocument(o).toJson(QJsonDocument::Compact);
    resp.status = status;
    return resp;
}

ApiResponse jsonResp(const QJsonArray &a, StatusCode status = StatusCode::Ok)
{
    ApiResponse resp;
    resp.body   = QJsonDocument(a).toJson(QJsonDocument::Compact);
    resp.status = status;
    return resp;
}

ApiResponse errResp(const QString &msg, StatusCode status)
{
    QJsonObject o;
    o["error"] = msg;
    return jsonResp(o, status);
}

ApiResponse unauthorized() { return errResp(QStringLiteral("authentication required"), StatusCode::Unauthorized); }
ApiResponse forbidden()    { return errResp(QStringLiteral("forbidden"), StatusCode::Forbidden); }

// Everything but the name of a job that is about to be saved. Empty = fine.
QString jobError(const tiBackupJob &job)
{
    if(job.pbs)
        for(const QString &id : job.pbs_backup_ids)
            if(!validPbsBackupId(id))
                return QStringLiteral("invalid PBS backup id (expected vm/<id>, ct/<id> or host/<id>)");
    for(const QString &s : { job.scriptBeforeBackup, job.scriptAfterBackup })
        if(!s.isEmpty() && TiBackupLib::confineToScriptsDir(s).isEmpty())
            return QStringLiteral("script path must be inside the configured scripts directory");
    QString err;
    return job.isValid(&err) ? QString() : err;
}

// Fields of an SSH server that is about to be saved or tested. Empty = fine.
QString sshServerError(const SSHServer &srv)
{
    QString err;
    if(!srv.isValid(&err))
        return err;
    if(!srv.hostkey.isEmpty() && !sshClient::validHostKey(srv.hostkey))
        return QStringLiteral("invalid SSH host key");
    return QString();
}

ApiResponse okResp()
{
    QJsonObject o;
    o["ok"] = true;
    return jsonResp(o);
}

// Confine a path to the configured paths/scripts directory. Delegates to the shared
// tiBackupLib resolver so the daemon (script read/write + job-save validation) and the
// backup worker (execution) agree, and so both are symlink-safe (canonical when the
// target exists, lexical containment when it doesn't yet). Empty = reject.
QString confineToScripts(const QString &path)
{
    return TiBackupLib::confineToScriptsDir(path);
}

bool saveScriptConfined(const QString &path, const QString &content)
{
    const QString target = confineToScripts(path);
    if(target.isEmpty())
        return false;
    QFile f(target);
    if(!f.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    QTextStream out(&f);
    out << content;
    f.close();
    return true;
}

// Resolve the confinement root for a local browse/mkdir request and clamp the
// requested path inside it. Shared by GET /api/browse (lists canonicalTarget) and
// POST /api/mkdir (creates a leaf under canonicalTarget) so the two can never drift.
// canonicalPath() only resolves EXISTING paths, which is fine here: browse lists an
// existing dir, and mkdir's `path` is the parent dir the client just listed.
struct BrowseTarget {
    bool ok = false;
    QString canonicalBase;
    QString canonicalTarget;   // clamped to inside canonicalBase
    QString errMsg;
    StatusCode errCode = StatusCode::BadRequest;
};

BrowseTarget resolveBrowseTarget(const QString &root, const QString &uuid, const QString &path)
{
    BrowseTarget r;
    tiConfMain cfg;
    QString base;
    if(root == QLatin1String("script"))
    {
        base = cfg.getValue("paths/scripts").toString();
    }
    else if(root == QLatin1String("dest"))
    {
        if(uuid.isEmpty())
        {
            r.errMsg = QStringLiteral("uuid required for dest browse");
            return r;
        }
        DeviceDiskPartition part = TiBackupLib::getPartitionByUUID(uuid);
        TiBackupLib lib;
        if(!lib.isMounted(&part))
        {
            r.errMsg  = QStringLiteral("partition not mounted");
            r.errCode = StatusCode::Conflict;
            return r;
        }
        base = lib.getMountDir(&part);
    }
    else
    {
        base = QStringLiteral("/");   // src / keyfile: full filesystem (authenticated admin)
    }

    if(base.isEmpty())
    {
        r.errMsg = QStringLiteral("invalid browse root");
        return r;
    }

    const QString canonicalBase = QDir(base).canonicalPath();
    if(canonicalBase.isEmpty())
    {
        r.errMsg  = QStringLiteral("browse root unavailable");
        r.errCode = StatusCode::NotFound;
        return r;
    }

    QString canonicalTarget = QDir(path.isEmpty() ? base : path).canonicalPath();
    // When base is "/", "base + '/'" would be "//"; use "/" as the prefix so
    // navigation into subdirectories of root is allowed.
    const QString baseSep = (canonicalBase == QLatin1String("/"))
        ? canonicalBase : canonicalBase + QLatin1Char('/');
    const bool insideBase = !canonicalTarget.isEmpty() &&
        (canonicalTarget == canonicalBase || canonicalTarget.startsWith(baseSep));
    if(!insideBase)
        canonicalTarget = canonicalBase;   // clamp escapes back to the confinement root

    r.ok = true;
    r.canonicalBase = canonicalBase;
    r.canonicalTarget = canonicalTarget;
    return r;
}

// Reply that also hands the browser a new session. The web process turns this into
// the Set-Cookie header (it knows whether the UI is served over TLS).
ApiResponse jsonRespLogin(const QJsonObject &o, const QString &token)
{
    // Couple the cookie's lifetime to the server-side session TTL (web/session_ttl,
    // default 3600 - same fallback as IpcServer) so the browser cookie and the
    // server session expire consistently.
    tiConfMain cfg;
    bool ok = false;
    int ttl = cfg.getValue("web/session_ttl").toInt(&ok);
    if(!ok || ttl <= 0)
        ttl = 3600;

    ApiResponse resp = jsonResp(o);
    resp.sessionAction = ApiResponse::SessionAction::Set;
    resp.sessionToken  = token;
    resp.sessionMaxAge = ttl;
    return resp;
}

QJsonObject parseBody(const ApiRequest &req)
{
    const QJsonDocument doc = QJsonDocument::fromJson(req.body());
    return doc.isObject() ? doc.object() : QJsonObject();
}

QString statusToString(backupManager::backupStatus s)
{
    switch(s)
    {
    case backupManager::backupStatus::running:  return QStringLiteral("running");
    case backupManager::backupStatus::failed:   return QStringLiteral("failed");
    case backupManager::backupStatus::finished: return QStringLiteral("finished");
    case backupManager::backupStatus::standby:  return QStringLiteral("standby");
    case backupManager::backupStatus::warning:  return QStringLiteral("warning");
    case backupManager::backupStatus::waiting:  return QStringLiteral("waiting");
    }
    return QStringLiteral("standby");
}

} // namespace

ApiRouter::ApiRouter(ApiDispatcher *dispatcher, backupManager *manager, SessionStore *sessions)
    : m_dispatcher(dispatcher), m_manager(manager), m_sessions(sessions)
{
}

bool ApiRouter::isAuthed(const ApiRequest &req) const
{
    return m_sessions->validate(req.sessionToken);
}

bool ApiRouter::csrfOk(const ApiRequest &req) const
{
    const QString want = m_sessions->csrfFor(req.sessionToken);
    if(want.isEmpty())
        return false;
    return req.csrfToken == want;
}

void ApiRouter::registerRoutes()
{
    registerAuthRoutes();
    registerReadRoutes();
    registerWriteRoutes();
}

void ApiRouter::registerAuthRoutes()
{
    // GET /api/health (public) -------------------------------------------------
    m_dispatcher->route("/api/health", [this]() {
        QJsonObject o;
        o["status"]     = QStringLiteral("ok");
        o["version"]    = QStringLiteral(TIBACKUP_VERSION);
        o["initSystem"] = (TiBackupLib::getSystemInitModel() == tiBackupInitSystem::Systemd)
                              ? QStringLiteral("systemd") : QStringLiteral("other");
        int running = 0;
        if(m_manager)
        {
            const QHash<QString, backupManager::backupStatus> *h = m_manager->getBackupStatus();
            for(auto it = h->cbegin(); it != h->cend(); ++it)
                if(it.value() == backupManager::backupStatus::running)
                    ++running;
        }
        o["runningJobs"] = running;
        return jsonResp(o);
    });

    // GET /api/auth/status (public) -------------------------------------------
    m_dispatcher->route("/api/auth/status", [this](const ApiRequest &req) {
        tiConfMain cfg;
        QJsonObject o;
        o["setupRequired"] = cfg.getValue("web/passhash").toString().isEmpty();
        const bool authed = isAuthed(req);
        o["authenticated"] = authed;
        // Hand the session's CSRF token back to an already-authenticated caller so
        // a page reload - which clears the in-memory token but keeps the session
        // cookie - can keep performing writes instead of 403-ing until re-login.
        // Only disclosed to a request that already carries the valid (HttpOnly,
        // SameSite=Strict) session cookie, so CSRF protection is not weakened.
        if(authed)
            o["csrf"] = m_sessions->csrfFor(req.sessionToken);
        return jsonResp(o);
    });

    // POST /api/setup {password, code} (public, one-shot) ----------------------
    m_dispatcher->route("/api/setup", Method::Post, [this](const ApiRequest &req) {
        tiConfMain cfg;
        if(!cfg.getValue("web/passhash").toString().isEmpty())
            return errResp(QStringLiteral("setup already completed"), StatusCode::Forbidden);

        const QJsonObject body = parseBody(req);
        const QString pw = body["password"].toString();
        if(pw.size() < 8)
            return errResp(QStringLiteral("password must be at least 8 characters"), StatusCode::BadRequest);

        // Only somebody with root access to this machine can know the code. Throttled
        // apart from the login, so that neither locks the other.
        const QString gate = QStringLiteral("setup ") + req.clientId;
        if(!m_sessions->loginAllowed(gate))
            return errResp(QStringLiteral("too many failed attempts, try again later"),
                           StatusCode::TooManyRequests);
        if(!setupcode::matches(body["code"].toString(), setupcode::pending(cfg)))
        {
            m_sessions->loginFailed(gate);
            return errResp(QStringLiteral("wrong setup code; get it on the server with: sudo tiBackup --setup-code"),
                           StatusCode::Forbidden);
        }
        m_sessions->loginSucceeded(gate);

        const QByteArray salt = passwordhash::generateSalt();
        cfg.setValue("web/salt", QString::fromLatin1(salt));
        cfg.setValue("web/passhash", passwordhash::hash(pw, salt));
        cfg.sync();
        setupcode::clear();

        QString csrf;
        const QString token = m_sessions->createSession(&csrf);
        QJsonObject o;
        o["ok"]   = true;
        o["csrf"] = csrf;
        return jsonRespLogin(o, token);
    });

    // POST /api/auth/login (public) -------------------------------------------
    m_dispatcher->route("/api/auth/login", Method::Post, [this](const ApiRequest &req) {
        const QString clientId = req.clientId;
        if(!m_sessions->loginAllowed(clientId))
            return errResp(QStringLiteral("too many failed attempts, try again later"),
                           StatusCode::TooManyRequests);

        tiConfMain cfg;
        const QString passhash = cfg.getValue("web/passhash").toString();
        const QByteArray salt  = cfg.getValue("web/salt").toString().toLatin1();
        if(passhash.isEmpty())
            return errResp(QStringLiteral("setup required"), StatusCode::Conflict);

        const QJsonObject body = parseBody(req);
        const QString pw = body["password"].toString();
        if(!passwordhash::verify(pw, salt, passhash))
        {
            m_sessions->loginFailed(clientId);
            return errResp(QStringLiteral("invalid credentials"), StatusCode::Unauthorized);
        }
        m_sessions->loginSucceeded(clientId);

        // We now hold a verified plaintext password: transparently migrate a
        // legacy (iterated-SHA-256) hash to the stronger PBKDF2 scheme.
        if(passwordhash::needsUpgrade(passhash))
        {
            const QByteArray newSalt = passwordhash::generateSalt();
            cfg.setValue("web/salt", QString::fromLatin1(newSalt));
            cfg.setValue("web/passhash", passwordhash::hash(pw, newSalt));
            cfg.sync();
        }

        QString csrf;
        const QString token = m_sessions->createSession(&csrf);
        QJsonObject o;
        o["ok"]   = true;
        o["csrf"] = csrf;
        return jsonRespLogin(o, token);
    });

    // POST /api/auth/logout (auth + csrf) -------------------------------------
    m_dispatcher->route("/api/auth/logout", Method::Post, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        m_sessions->drop(req.sessionToken);
        QJsonObject o;
        o["ok"] = true;
        ApiResponse resp = jsonResp(o);
        resp.sessionAction = ApiResponse::SessionAction::Clear;
        return resp;
    });
}

void ApiRouter::registerReadRoutes()
{
    // GET /api/prefs ----------------------------------------------------------
    m_dispatcher->route("/api/prefs", Method::Get, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        tiConfMain cfg;
        QJsonObject o;
        o["debug"] = cfg.getValue("main/debug").toBool();

        QJsonObject paths;
        paths["backupjobs"] = cfg.getValue("paths/backupjobs").toString();
        paths["pbservers"]  = cfg.getValue("paths/pbservers").toString();
        paths["logs"]       = cfg.getValue("paths/logs").toString();
        paths["scripts"]    = cfg.getValue("paths/scripts").toString();
        o["paths"] = paths;

        QJsonObject smtp;
        smtp["server"]   = cfg.getValue("smtp/server").toString();
        smtp["port"]     = cfg.getValue("smtp/port").toInt();
        smtp["security"] = cfg.getValue("smtp/security").toString();   // none|starttls|ssl
        smtp["auth"]     = cfg.getValue("smtp/auth").toBool();
        smtp["username"] = cfg.getValue("smtp/username").toString();
        smtp["from"]     = cfg.getValue("smtp/from").toString();
        // Write-only: never return the SMTP password to the client. Expose only
        // whether one is set so the UI can show a "keep existing" placeholder.
        smtp["password_set"] = !cfg.getValue("smtp/password").toString().isEmpty();
        o["smtp"] = smtp;

        return jsonResp(o);
    });

    // GET /api/jobs (list + live status) --------------------------------------
    m_dispatcher->route("/api/jobs", Method::Get, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        tiConfBackupJobs jobs;
        QJsonArray arr;
        for(const tiBackupJob &job : jobs.getJobs())
        {
            QJsonObject o;
            o["name"]           = job.name;
            o["device"]         = job.device;
            o["partition_uuid"] = job.partition_uuid;
            o["status"]         = statusToString(m_manager->getBackupStatus(job.name));
            arr.append(o);
        }
        return jsonResp(arr);
    });

    // GET /api/jobs/<name> (full job) -----------------------------------------
    m_dispatcher->route("/api/jobs/<arg>", Method::Get,
        [this](const QString &name, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        tiConfBackupJobs jobs;
        std::optional<tiBackupJob> job = jobs.getJobByName(name);
        if(!job) return errResp(QStringLiteral("job not found"), StatusCode::NotFound);
        QJsonObject o = jsonmap::jobToJson(*job);
        o["status"] = statusToString(m_manager->getBackupStatus(name));
        return jsonResp(o);
    });

    // GET /api/devices --------------------------------------------------------
    m_dispatcher->route("/api/devices", [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        TiBackupLib lib;
        QList<DeviceDisk> disks = lib.getAttachedDisks();
        QJsonArray arr;
        for(DeviceDisk &d : disks)
        {
            d.readPartitions();
            arr.append(jsonmap::diskToJson(d));
        }
        return jsonResp(arr);
    });

    // GET /api/devices/partition/<uuid> ---------------------------------------
    m_dispatcher->route("/api/devices/partition/<arg>", Method::Get,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        DeviceDiskPartition part = TiBackupLib::getPartitionByUUID(uuid);
        if(part.uuid.isEmpty())
            return errResp(QStringLiteral("partition not found"), StatusCode::NotFound);
        TiBackupLib lib;
        QJsonObject o = jsonmap::partitionToJson(part);
        o["mounted"]  = lib.isMounted(&part);
        o["mountDir"] = lib.getMountDir(&part);
        return jsonResp(o);
    });

    // GET /api/pbs (list, secrets omitted) ------------------------------------
    m_dispatcher->route("/api/pbs", Method::Get, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        QJsonArray arr;
        for(const PBServer &srv : tiConfPBServers::instance()->getItems())
            arr.append(jsonmap::pbServerToJson(srv, false));
        return jsonResp(arr);
    });

    // GET /api/pbs/<uuid> -----------------------------------------------------
    m_dispatcher->route("/api/pbs/<arg>", Method::Get,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        std::optional<PBServer> srv = tiConfPBServers::instance()->getItemByUuid(uuid);
        if(!srv) return errResp(QStringLiteral("server not found"), StatusCode::NotFound);
        return jsonResp(jsonmap::pbServerToJson(*srv, false));
    });

    // GET /api/ssh (list, secrets omitted) ------------------------------------
    m_dispatcher->route("/api/ssh", Method::Get, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        QJsonArray arr;
        for(const SSHServer &srv : tiConfSSHServers::instance()->getItems())
            arr.append(jsonmap::sshServerToJson(srv, false));
        return jsonResp(arr);
    });

    // GET /api/ssh/<uuid> -----------------------------------------------------
    m_dispatcher->route("/api/ssh/<arg>", Method::Get,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        std::optional<SSHServer> srv = tiConfSSHServers::instance()->getItemByUuid(uuid);
        if(!srv) return errResp(QStringLiteral("server not found"), StatusCode::NotFound);
        return jsonResp(jsonmap::sshServerToJson(*srv, false));
    });

    // GET /api/logs/main?lines=N ----------------------------------------------
    m_dispatcher->route("/api/logs/main", [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        int lines = req.query().queryItemValue("lines").toInt();
        if(lines <= 0) lines = 200;

        tiConfMain cfg;
        const QString path = cfg.getValue("paths/logs").toString() + "/tibackup.log";
        QByteArray content;
        QFile f(path);
        if(f.open(QIODevice::ReadOnly))
        {
            if(f.size() > kMaxLogTailBytes)
                f.seek(f.size() - kMaxLogTailBytes);
            content = f.readAll();
            f.close();
        }
        const QList<QByteArray> all = content.split('\n');
        QStringList out;
        const int start = qMax(0, static_cast<int>(all.size()) - lines);
        for(int i = start; i < all.size(); ++i)
            out << QString::fromUtf8(all[i]);

        QJsonObject o;
        o["text"] = out.join('\n');
        return jsonResp(o);
    });

    // GET /api/logs/runs ------------------------------------------------------
    m_dispatcher->route("/api/logs/runs", [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        tiConfMain cfg;
        QDir d(cfg.getLogsDetailDir());
        QJsonArray arr;
        const QFileInfoList list = d.entryInfoList(QStringList() << "*.log", QDir::Files, QDir::Name);
        for(const QFileInfo &fi : list)
        {
            const QString base = fi.completeBaseName();   // <date>__<name>
            const QStringList parts = base.split(QStringLiteral("__"));
            QJsonObject o;
            o["file"] = base;
            o["date"] = parts.value(0);
            o["name"] = parts.value(1);
            arr.append(o);
        }
        return jsonResp(arr);
    });

    // GET /api/logs/runs/<file>[?offset=N] ------------------------------------
    // Without offset: the file, tail-capped to kMaxLogTailBytes, plus its current
    // size as "offset". With a valid offset: only the bytes appended since that
    // position (live tail). offset<0 or offset>size (truncation/rotation) falls back
    // to a full tail-capped read. Response: {text, offset}.
    m_dispatcher->route("/api/logs/runs/<arg>", Method::Get,
        [this](const QString &file, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(file.contains('/') || file.contains(QStringLiteral("..")))
            return errResp(QStringLiteral("invalid file"), StatusCode::BadRequest);

        tiConfMain cfg;
        const QString full = cfg.getLogsDetailDir() + "/" + file + ".log";
        QFile f(full);
        if(!f.open(QIODevice::ReadOnly | QIODevice::Text))
            return errResp(QStringLiteral("log not found"), StatusCode::NotFound);

        const qint64 size = f.size();
        bool hasOffset = false;
        const qint64 offset = req.query().queryItemValue("offset").toLongLong(&hasOffset);
        const bool wantFull = req.query().queryItemValue("full") == QLatin1String("1");

        QJsonObject o;
        if(hasOffset && offset >= 0 && offset <= size)
        {
            // Live-tail delta: only the bytes appended since the client's offset.
            f.seek(offset);
            o["text"]      = QString::fromUtf8(f.readAll());
            o["truncated"] = false;
        }
        else
        {
            const LogView v = readLogForView(f, wantFull);
            o["text"]      = v.text;
            o["truncated"] = v.truncated;
        }
        f.close();
        o["offset"] = size;
        return jsonResp(o);
    });

    // GET /api/logs/rsync -----------------------------------------------------
    // Lists the per-job raw rsync --log-file logs (<paths/logs>/<job>/*.log, written
    // when a job has "Save logs" enabled), grouped client-side by job. Excludes the
    // backup_detail narrative logs (served by /api/logs/runs).
    m_dispatcher->route("/api/logs/rsync", [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        tiConfMain cfg;
        QDir root(cfg.getValue("paths/logs").toString());
        QJsonArray arr;
        const QFileInfoList jobDirs = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for(const QFileInfo &jobDir : jobDirs)
        {
            const QString job = jobDir.fileName();
            if(job == tibackup_config::backup_detail_folder)
                continue;
            QDir jd(jobDir.absoluteFilePath());
            const QFileInfoList files = jd.entryInfoList(QStringList() << "*.log", QDir::Files, QDir::Name);
            for(const QFileInfo &fi : files)
            {
                const QString base = fi.completeBaseName();   // <yyyyMMdd-hhmmss>_<idx>
                // Display date from the "<yyyyMMdd-hhmmss>_..." prefix; fall back to mtime.
                const QDateTime dt = QDateTime::fromString(base.section(QLatin1Char('_'), 0, 0),
                                                           QStringLiteral("yyyyMMdd-hhmmss"));
                QJsonObject o;
                o["job"]  = job;
                o["file"] = base;
                o["date"] = (dt.isValid() ? dt : fi.lastModified()).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
                arr.append(o);
            }
        }
        return jsonResp(arr);
    });

    // GET /api/logs/rsync/<job>/<file> ----------------------------------------
    m_dispatcher->route("/api/logs/rsync/<arg>/<arg>", Method::Get,
        [this](const QString &job, const QString &file, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!validIdentifier(job) || job == tibackup_config::backup_detail_folder)
            return errResp(QStringLiteral("invalid job"), StatusCode::BadRequest);
        if(file.contains('/') || file.contains(QStringLiteral("..")))
            return errResp(QStringLiteral("invalid file"), StatusCode::BadRequest);

        tiConfMain cfg;
        const bool wantFull = req.query().queryItemValue("full") == QLatin1String("1");
        const QString full = cfg.getValue("paths/logs").toString() + "/" + job + "/" + file + ".log";
        QFile f(full);
        if(!f.open(QIODevice::ReadOnly | QIODevice::Text))
            return errResp(QStringLiteral("log not found"), StatusCode::NotFound);
        const LogView v = readLogForView(f, wantFull);
        f.close();

        QJsonObject o;
        o["text"]      = v.text;
        o["truncated"] = v.truncated;
        return jsonResp(o);
    });

    // GET /api/browse?root=&path=&uuid=&files= --------------------------------
    m_dispatcher->route("/api/browse", [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        const QUrlQuery q(req.query());
        const QString root = q.queryItemValue("root");
        const QString path = q.queryItemValue("path", QUrl::FullyDecoded);
        const QString uuid = q.queryItemValue("uuid");
        const bool files   = q.queryItemValue("files") == QLatin1String("1");

        const BrowseTarget bt = resolveBrowseTarget(root, uuid, path);
        if(!bt.ok)
            return errResp(bt.errMsg, bt.errCode);
        const QString canonicalBase   = bt.canonicalBase;
        const QString canonicalTarget = bt.canonicalTarget;
        // When base is "/", "base + '/'" would be "//"; use "/" as the prefix so the
        // parent-clamp below allows subdirectories of root.
        const QString baseSep = (canonicalBase == QLatin1String("/"))
            ? canonicalBase : canonicalBase + QLatin1Char('/');

        QDir::Filters filt = QDir::Dirs | QDir::NoDotAndDotDot;
        if(files)
            filt |= QDir::Files;

        QJsonArray entries;
        const QFileInfoList list = QDir(canonicalTarget).entryInfoList(filt, QDir::Name | QDir::DirsFirst);
        for(const QFileInfo &fi : list)
        {
            QJsonObject e;
            e["name"]  = fi.fileName();
            e["isDir"] = fi.isDir();
            e["size"]  = static_cast<qint64>(fi.isDir() ? 0 : fi.size());
            e["mtime"] = fi.lastModified().toSecsSinceEpoch();
            entries.append(e);
        }

        QString parent = (canonicalTarget == canonicalBase)
            ? canonicalBase : QFileInfo(canonicalTarget).absolutePath();
        if(!(parent == canonicalBase || parent.startsWith(baseSep)))
            parent = canonicalBase;

        QJsonObject o;
        o["base"]    = canonicalBase;
        o["path"]    = canonicalTarget;
        o["parent"]  = parent;
        o["entries"] = entries;
        return jsonResp(o);
    });

    // GET /api/scripts?path= (read confined script) ---------------------------
    m_dispatcher->route("/api/scripts", Method::Get, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        const QString path = req.query().queryItemValue("path", QUrl::FullyDecoded);
        const QString target = confineToScripts(path);
        if(target.isEmpty())
            return errResp(QStringLiteral("path outside scripts directory"), StatusCode::Forbidden);
        QFile f(target);
        if(!f.open(QIODevice::ReadOnly | QIODevice::Text))
            return errResp(QStringLiteral("script not found"), StatusCode::NotFound);
        QJsonObject o;
        o["path"]    = target;
        o["content"] = QString::fromUtf8(f.readAll());
        return jsonResp(o);
    });
}

void ApiRouter::registerWriteRoutes()
{
    // PUT /api/prefs ----------------------------------------------------------
    m_dispatcher->route("/api/prefs", Method::Put, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        const QJsonObject b = parseBody(req);
        const QStringList pathKeys{ QStringLiteral("backupjobs"), QStringLiteral("pbservers"), QStringLiteral("logs") };
        // Check first, so that a rejected request changes nothing.
        const QJsonObject newPaths = b["paths"].toObject();
        for(const QString &k : pathKeys)
            if(newPaths.contains(k) && !tiBackupJob::isValidSource(newPaths[k].toString()))
                return errResp(QStringLiteral("paths/%1 must be an absolute path").arg(k), StatusCode::BadRequest);
        tiConfMain cfg;
        if(b.contains("debug"))
        {
            const bool dbg = b["debug"].toBool();
            cfg.setValue("main/debug", dbg);
            tibackup::setDebugLogging(dbg);   // take effect without a daemon restart
        }
        if(b.contains("paths"))
        {
            // NOTE: "scripts" is deliberately NOT settable here. It is the confinement
            // root for pre/post-backup scripts; letting the web layer move it would let
            // a session redirect script writes/reads to an arbitrary directory. The
            // scripts directory can only be changed by a root admin in main.conf.
            for(const QString &k : pathKeys)
                if(newPaths.contains(k))
                    cfg.setValue("paths/" + k, newPaths[k].toString());
        }
        if(b.contains("smtp"))
        {
            const QJsonObject s = b["smtp"].toObject();
            if(s.contains("server"))   cfg.setValue("smtp/server", s["server"].toString());
            if(s.contains("port"))     cfg.setValue("smtp/port", s["port"].toInt());
            if(s.contains("security")) cfg.setValue("smtp/security", s["security"].toString());
            if(s.contains("auth"))     cfg.setValue("smtp/auth", s["auth"].toBool());
            if(s.contains("username")) cfg.setValue("smtp/username", s["username"].toString());
            if(s.contains("from"))     cfg.setValue("smtp/from", s["from"].toString());
            // Write-only: only overwrite the stored password when a non-empty value
            // is supplied. An omitted/empty field means "keep the current password".
            if(s.contains("password"))
            {
                const QString pw = s["password"].toString();
                if(!pw.isEmpty())
                    cfg.setValue("smtp/password",
                        QString::fromLatin1(pw.toUtf8().toBase64()));
            }
        }
        cfg.sync();
        return okResp();
    });

    // POST /api/prefs/test-mail {recipient, smtp:{...}} -----------------------
    // Sends a test message over the same transport as backup notifications. The
    // smtp block is optional: supplied fields let the admin test UNSAVED changes;
    // anything omitted falls back to the stored config. Write-only password: an
    // empty/omitted password uses the stored (base64) one.
    m_dispatcher->route("/api/prefs/test-mail", Method::Post,
        [this](const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        if(!csrfOk(req))   return QtConcurrent::run([]{ return forbidden(); });

        const QJsonObject b = parseBody(req);
        const QString recipient = b["recipient"].toString().trimmed();
        if(recipient.isEmpty())
            return QtConcurrent::run([]{ return errResp(QStringLiteral("recipient required"), StatusCode::BadRequest); });

        tiConfMain cfg;
        const QJsonObject s = b.value("smtp").toObject();
        tiBackupMailer::Params p;
        p.server   = s.contains("server")   ? s["server"].toString()  : cfg.getValue("smtp/server").toString();
        p.port     = s.contains("port")     ? s["port"].toInt()        : cfg.getValue("smtp/port").toInt();
        p.security = tiBackupMailer::securityFromString(
                        s.contains("security") ? s["security"].toString() : cfg.getValue("smtp/security").toString());
        p.auth     = s.contains("auth")     ? s["auth"].toBool()       : cfg.getValue("smtp/auth").toBool();
        p.username = s.contains("username") ? s["username"].toString() : cfg.getValue("smtp/username").toString();
        p.from     = s.contains("from")     ? s["from"].toString()     : cfg.getValue("smtp/from").toString();
        const QString typedPw = s.value("password").toString();
        p.password = typedPw.isEmpty()
            ? QString::fromUtf8(QByteArray::fromBase64(cfg.getValue("smtp/password").toString().toLatin1()))
            : typedPw;

        if(p.server.isEmpty())
            return QtConcurrent::run([]{ return errResp(QStringLiteral("SMTP server not configured"), StatusCode::BadRequest); });

        // Poco's SMTP send blocks on the network; run it off the main event loop.
        return QtConcurrent::run([p, recipient]() -> ApiResponse {
            const tiBackupMailer::Result r = tiBackupMailer::send(
                p, recipient,
                QStringLiteral("tiBackup test mail"),
                QStringLiteral("This is a test message from tiBackup.\n\n"
                               "If you received it, your SMTP settings are working."));
            if(!r.ok)
                return errResp(r.message.isEmpty() ? QStringLiteral("send failed") : r.message,
                               StatusCode::BadGateway);
            return okResp();
        });
    });

    // POST /api/jobs (create) -------------------------------------------------
    m_dispatcher->route("/api/jobs", Method::Post, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        const tiBackupJob job = jsonmap::jobFromJson(parseBody(req));
        if(!validIdentifier(job.name))
            return errResp(QStringLiteral("invalid job name (allowed: letters, digits, . _ -)"),
                           StatusCode::BadRequest);
        const QString err = jobError(job);
        if(!err.isEmpty())
            return errResp(err, StatusCode::BadRequest);
        tiConfBackupJobs jobs;
        if(jobs.getJobByName(job.name))
            return errResp(QStringLiteral("a job with that name already exists"), StatusCode::Conflict);
        jobs.saveBackupJob(job);
        return okResp();
    });

    // PUT /api/jobs/<name> (update, rename if name changed) -------------------
    m_dispatcher->route("/api/jobs/<arg>", Method::Put,
        [this](const QString &name, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validIdentifier(name))
            return errResp(QStringLiteral("invalid job name"), StatusCode::BadRequest);
        tiBackupJob job = jsonmap::jobFromJson(parseBody(req));
        const QString err = jobError(job);
        if(!err.isEmpty())
            return errResp(err, StatusCode::BadRequest);
        tiConfBackupJobs jobs;
        if(!jobs.getJobByName(name))
            return errResp(QStringLiteral("job not found"), StatusCode::NotFound);
        if(!job.name.isEmpty() && job.name != name)
        {
            // The run is known by its name, it would be lost (waiting) or untraceable.
            const backupManager::backupStatus status = m_manager->getBackupStatus(name);
            if(status == backupManager::backupStatus::running || status == backupManager::backupStatus::waiting)
                return errResp(QStringLiteral("the job cannot be renamed while it is running or waiting"), StatusCode::Conflict);
            if(!validIdentifier(job.name))
                return errResp(QStringLiteral("invalid job name"), StatusCode::BadRequest);
            if(!jobs.renameJob(name, job.name))
                return errResp(QStringLiteral("rename failed (target exists?)"), StatusCode::Conflict);
        }
        else
        {
            job.name = name;
        }
        jobs.saveBackupJob(job);
        return okResp();
    });

    // DELETE /api/jobs/<name> -------------------------------------------------
    m_dispatcher->route("/api/jobs/<arg>", Method::Delete,
        [this](const QString &name, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validIdentifier(name))
            return errResp(QStringLiteral("invalid job name"), StatusCode::BadRequest);
        tiConfBackupJobs jobs;
        if(!jobs.removeJobByName(name))
            return errResp(QStringLiteral("delete failed"), StatusCode::NotFound);
        m_manager->cancelWaiting(name);
        return okResp();
    });

    // POST /api/jobs/<name>/start --------------------------------------------
    // "started": accepted; "queued": it waits because another backup uses the same disk.
    m_dispatcher->route("/api/jobs/<arg>/start", Method::Post,
        [this](const QString &name, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        const bool started = m_manager->startBackup(name);
        QJsonObject o;
        o["ok"]      = true;
        o["started"] = started;
        o["queued"]  = started && m_manager->getBackupStatus(name) == backupManager::backupStatus::waiting;
        return jsonResp(o);
    });

    // POST /api/jobs/<name>/cancel (only while it is waiting) -----------------
    m_dispatcher->route("/api/jobs/<arg>/cancel", Method::Post,
        [this](const QString &name, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!m_manager->cancelWaiting(name))
            return errResp(QStringLiteral("the job is not waiting"), StatusCode::Conflict);
        return okResp();
    });

    // POST /api/pbs (create) --------------------------------------------------
    m_dispatcher->route("/api/pbs", Method::Post, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        PBServer srv = jsonmap::pbServerFromJson(parseBody(req));
        if(srv.name.isEmpty() || srv.host.isEmpty())
            return errResp(QStringLiteral("name and host required"), StatusCode::BadRequest);
        // The uuid becomes the on-disk file name; reject a client-supplied value
        // that isn't a plain uuid so it can't traverse out of the pbservers dir.
        if(!validUuid(srv.uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        tiConfPBServers::instance()->saveItem(srv);
        QJsonObject o;
        o["ok"]   = true;
        o["uuid"] = srv.uuid;
        return jsonResp(o);
    });

    // PUT /api/pbs/<uuid> (update; secrets preserved if omitted) -------------
    m_dispatcher->route("/api/pbs/<arg>", Method::Put,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validUuid(uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        std::optional<PBServer> existing = tiConfPBServers::instance()->getItemByUuid(uuid);
        if(!existing)
            return errResp(QStringLiteral("server not found"), StatusCode::NotFound);
        PBServer srv = jsonmap::pbServerFromJson(parseBody(req));
        srv.uuid = uuid;
        if(srv.password.isEmpty()) srv.password = existing->password;
        if(srv.keypass.isEmpty())  srv.keypass  = existing->keypass;
        tiConfPBServers::instance()->saveItem(srv);
        return okResp();
    });

    // DELETE /api/pbs/<uuid> --------------------------------------------------
    m_dispatcher->route("/api/pbs/<arg>", Method::Delete,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validUuid(uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        if(!tiConfPBServers::instance()->removeItemByUuid(uuid))
            return errResp(QStringLiteral("delete failed"), StatusCode::NotFound);
        return okResp();
    });

    // POST /api/pbs/test {uuid[, fingerprint]} or {host, port, username, password, fingerprint}
    // Logs in only if the server presents the expected certificate; otherwise nothing
    // is sent to it and "state" asks the admin to compare the fingerprint:
    //   ok        certificate is the expected one; "ok"/"status" tell how the login went
    //   unpinned  no fingerprint is known yet
    //   mismatch  the certificate is not the expected one
    //   error     no TLS connection
    // A fingerprint in the request (one the admin has just confirmed) takes precedence
    // over the stored one. Nothing is saved here.
    m_dispatcher->route("/api/pbs/test", Method::Post,
        [this](const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        if(!csrfOk(req))   return QtConcurrent::run([]{ return forbidden(); });
        const QJsonObject b = parseBody(req);
        QString host, user, pass, pinnedFp;
        int port = 8007;
        // Test an existing, saved server by uuid; otherwise test the inline
        // host/user/pass from the form. The "Add server" form always carries a
        // uuid key (empty string for a not-yet-saved server), so check that the
        // uuid is non-empty rather than merely present - an empty uuid means
        // "new server, use the inline fields", not "look up server ''".
        const QString uuid = b.value("uuid").toString();
        if(!uuid.isEmpty())
        {
            std::optional<PBServer> s = tiConfPBServers::instance()->getItemByUuid(uuid);
            if(!s) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
            host = s->host; port = s->port; user = s->username; pass = s->password;
            pinnedFp = s->fingerprint;
        }
        else
        {
            host = b["host"].toString();
            port = b["port"].toInt(8007);
            user = b["username"].toString();
            pass = b["password"].toString();
        }
        const QString confirmedFp = b["fingerprint"].toString();
        const QString expectedFp  = confirmedFp.isEmpty() ? pinnedFp : confirmedFp;
        // The PBS auth blocks on a nested event loop; run it off the main thread and
        // return a QFuture so the scheduler/other requests keep being served. Capture
        // only values (never req/this): the request may be gone before this runs.
        return QtConcurrent::run([host, port, user, pass, expectedFp]() -> ApiResponse {
            pbsClient *c = pbsClient::instanceUnique();
            c->setCaptureMode(true);
            c->setExpectedFingerprint(expectedFp);
            const HttpStatus::Code code = c->auth(host, port, user, pass);
            const QString presented = c->capturedFingerprint();
            delete c;   // deterministic teardown (no persistent event loop on this pool thread)

            QString state = QStringLiteral("ok");
            if(presented.isEmpty())
                state = QStringLiteral("error");
            else if(expectedFp.isEmpty())
                state = QStringLiteral("unpinned");
            else if(!pbsClient::fingerprintMatches(presented, expectedFp))
                state = QStringLiteral("mismatch");

            QJsonObject o;
            o["ok"]          = state == QLatin1String("ok") && HttpStatus::isSuccessful(code);
            o["state"]       = state;
            o["status"]      = static_cast<int>(code);
            o["fingerprint"] = presented;
            o["expected"]    = expectedFp;
            return jsonResp(o);
        });
    });

    // GET /api/pbs/<uuid>/datastores -----------------------------------------
    m_dispatcher->route("/api/pbs/<arg>/datastores", Method::Get,
        [this](const QString &uuid, const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        std::optional<PBServer> s = tiConfPBServers::instance()->getItemByUuid(uuid);
        if(!s) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
        const PBServer pb = *s;   // copy for the worker; never dereference the singleton off-thread
        return QtConcurrent::run([pb]() -> ApiResponse {
            pbsClient *c = pbsClient::instanceUnique();
            c->setExpectedFingerprint(pb.fingerprint);
            if(!HttpStatus::isSuccessful(c->auth(pb.host, pb.port, pb.username, pb.password)))
            {
                delete c;
                return errResp(QStringLiteral("PBS authentication failed"), StatusCode::BadGateway);
            }
            const pbsClient::HttpResponse resp = c->getDatastores();
            delete c;
            if(!HttpStatus::isSuccessful(resp.status))
                return errResp(QStringLiteral("PBS request failed"), StatusCode::BadGateway);
            return jsonResp(resp.data.object().value("data").toArray());
        });
    });

    // GET /api/pbs/<uuid>/datastores/<ds>/groups -----------------------------
    m_dispatcher->route("/api/pbs/<arg>/datastores/<arg>/groups", Method::Get,
        [this](const QString &uuid, const QString &datastore, const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        std::optional<PBServer> s = tiConfPBServers::instance()->getItemByUuid(uuid);
        if(!s) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
        const PBServer pb = *s;
        return QtConcurrent::run([pb, datastore]() -> ApiResponse {
            pbsClient *c = pbsClient::instanceUnique();
            c->setExpectedFingerprint(pb.fingerprint);
            if(!HttpStatus::isSuccessful(c->auth(pb.host, pb.port, pb.username, pb.password)))
            {
                delete c;
                return errResp(QStringLiteral("PBS authentication failed"), StatusCode::BadGateway);
            }
            const pbsClient::HttpResponse resp = c->getDatastoreGroups(datastore);
            delete c;
            if(!HttpStatus::isSuccessful(resp.status))
                return errResp(QStringLiteral("PBS request failed"), StatusCode::BadGateway);
            return jsonResp(resp.data.object().value("data").toArray());
        });
    });

    // POST /api/ssh (create) --------------------------------------------------
    m_dispatcher->route("/api/ssh", Method::Post, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        SSHServer srv = jsonmap::sshServerFromJson(parseBody(req));
        if(srv.name.isEmpty() || srv.host.isEmpty() || srv.username.isEmpty())
            return errResp(QStringLiteral("name, host and username required"), StatusCode::BadRequest);
        // The uuid becomes the on-disk file name; reject a client-supplied value
        // that isn't a plain uuid so it can't traverse out of the sshservers dir.
        if(!validUuid(srv.uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        const QString err = sshServerError(srv);
        if(!err.isEmpty())
            return errResp(err, StatusCode::BadRequest);
        tiConfSSHServers::instance()->saveItem(srv);
        QJsonObject o;
        o["ok"]   = true;
        o["uuid"] = srv.uuid;
        return jsonResp(o);
    });

    // PUT /api/ssh/<uuid> (update; hostkey/keypass preserved if omitted) ------
    m_dispatcher->route("/api/ssh/<arg>", Method::Put,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validUuid(uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        std::optional<SSHServer> existing = tiConfSSHServers::instance()->getItemByUuid(uuid);
        if(!existing)
            return errResp(QStringLiteral("server not found"), StatusCode::NotFound);
        SSHServer srv = jsonmap::sshServerFromJson(parseBody(req));
        srv.uuid = uuid;
        if(srv.keypass.isEmpty()) srv.keypass = existing->keypass;
        if(srv.hostkey.isEmpty()) srv.hostkey = existing->hostkey;
        const QString err = sshServerError(srv);
        if(!err.isEmpty())
            return errResp(err, StatusCode::BadRequest);
        tiConfSSHServers::instance()->saveItem(srv);
        return okResp();
    });

    // DELETE /api/ssh/<uuid> --------------------------------------------------
    m_dispatcher->route("/api/ssh/<arg>", Method::Delete,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(!validUuid(uuid))
            return errResp(QStringLiteral("invalid server id"), StatusCode::BadRequest);
        if(!tiConfSSHServers::instance()->removeItemByUuid(uuid))
            return errResp(QStringLiteral("delete failed"), StatusCode::NotFound);
        return okResp();
    });

    // POST /api/ssh/test {uuid[, hostkey]} or the fields of a new server
    // Same idea as /api/pbs/test: public-key auth is only tried against a host whose key
    // is the expected one. "state" is ok | unpinned | mismatch | error; "hostkey" and
    // "fingerprint" are what the server presents, "expected" is the fingerprint of the
    // key that was expected. A hostkey in the request (one the admin has just confirmed)
    // takes precedence over the stored one. Nothing is saved here.
    m_dispatcher->route("/api/ssh/test", Method::Post,
        [this](const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        if(!csrfOk(req))   return QtConcurrent::run([]{ return forbidden(); });
        const QJsonObject b = parseBody(req);
        SSHServer srv;
        const QString uuid = b.value("uuid").toString();
        if(!uuid.isEmpty())
        {
            std::optional<SSHServer> s = tiConfSSHServers::instance()->getItemByUuid(uuid);
            if(!s) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
            srv = *s;
            if(!b["hostkey"].toString().isEmpty())
                srv.hostkey = b["hostkey"].toString();
        }
        else
        {
            srv = jsonmap::sshServerFromJson(b);
        }
        const QString err = sshServerError(srv);
        if(!err.isEmpty())
            return QtConcurrent::run([err]{ return errResp(err, StatusCode::BadRequest); });
        // sshClient::test() blocks on ssh-keyscan/ssh (up to ~20s each) via
        // QProcess::waitForFinished, which would freeze the main loop; run it off-thread.
        return QtConcurrent::run([srv]() -> ApiResponse {
            const sshClient::TestResult tr = sshClient::test(srv);

            QString state = QStringLiteral("ok");
            if(tr.hostkey.isEmpty())
                state = QStringLiteral("error");
            else if(srv.hostkey.isEmpty())
                state = QStringLiteral("unpinned");
            else if(!sshClient::hostKeysMatch(srv.hostkey, tr.hostkey))
                state = QStringLiteral("mismatch");

            QJsonObject o;
            o["ok"]          = tr.ok;
            o["state"]       = state;
            o["fingerprint"] = tr.fingerprint;
            o["hostkey"]     = tr.hostkey;
            if(state == QLatin1String("mismatch"))
                o["expected"] = sshClient::keyFingerprint(srv.hostkey);
            if(!tr.ok)
                o["message"] = tr.message;
            return jsonResp(o);
        });
    });

    // GET /api/ssh/<uuid>/browse?path= (remote directory listing over SSH) -----
    // Returns the same {base, path, parent, entries} shape as /api/browse so the
    // frontend path picker can render it unchanged.
    m_dispatcher->route("/api/ssh/<arg>/browse", Method::Get,
        [this](const QString &uuid, const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        std::optional<SSHServer> srvOpt = tiConfSSHServers::instance()->getItemByUuid(uuid);
        if(!srvOpt) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
        const SSHServer srv = *srvOpt;   // copy for the worker

        const QString path = req.query().queryItemValue("path", QUrl::FullyDecoded);
        const QString target = path.isEmpty() ? QStringLiteral("/") : path;

        // listDir() blocks on a remote ssh ls (up to ~20s); run it off the main thread.
        return QtConcurrent::run([srv, target]() -> ApiResponse {
            const sshClient::ListResult lr = sshClient::listDir(srv, target);
            if(!lr.ok)
                return errResp(lr.message.isEmpty() ? QStringLiteral("remote listing failed") : lr.message,
                               StatusCode::BadGateway);

            QJsonArray entries;
            for(const sshClient::DirEntry &e : lr.entries)
            {
                QJsonObject je;
                je["name"]  = e.name;
                je["isDir"] = e.isDir;
                je["size"]  = static_cast<qint64>(e.size);
                je["mtime"] = static_cast<qint64>(e.mtime);
                entries.append(je);
            }

            // POSIX string math: the remote path has no local canonicalisation.
            QString parent;
            if(target == QLatin1String("/"))
            {
                parent = QStringLiteral("/");
            }
            else
            {
                const int idx = target.lastIndexOf('/');
                parent = (idx <= 0) ? QStringLiteral("/") : target.left(idx);
            }

            QJsonObject o;
            o["base"]    = QStringLiteral("/");
            o["path"]    = target;
            o["parent"]  = parent;
            o["entries"] = entries;
            return jsonResp(o);
        });
    });

    // POST /api/mkdir {root, uuid, path, name} (create a folder, local) --------
    m_dispatcher->route("/api/mkdir", Method::Post, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        const QJsonObject b = parseBody(req);
        const QString root = b["root"].toString();
        const QString uuid = b["uuid"].toString();
        const QString path = b["path"].toString();
        const QString name = b["name"].toString();
        if(!validIdentifier(name))
            return errResp(QStringLiteral("invalid folder name"), StatusCode::BadRequest);

        // Same base resolution + confinement as GET /api/browse; canonicalTarget is
        // the (existing) parent directory the folder is created under.
        const BrowseTarget bt = resolveBrowseTarget(root, uuid, path);
        if(!bt.ok)
            return errResp(bt.errMsg, bt.errCode);

        QDir parent(bt.canonicalTarget);
        if(parent.exists(name))
            return errResp(QStringLiteral("a file or folder with that name already exists"),
                           StatusCode::Conflict);
        if(!parent.mkdir(name))
            return errResp(QStringLiteral("could not create folder (permission denied?)"),
                           StatusCode::InternalServerError);

        QJsonObject o;
        o["ok"]   = true;
        o["path"] = bt.canonicalTarget + QLatin1Char('/') + name;
        return jsonResp(o);
    });

    // POST /api/ssh/<uuid>/mkdir {path, name} (create a folder, remote) --------
    m_dispatcher->route("/api/ssh/<arg>/mkdir", Method::Post,
        [this](const QString &uuid, const ApiRequest &req) -> QFuture<ApiResponse> {
        if(!isAuthed(req)) return QtConcurrent::run([]{ return unauthorized(); });
        if(!csrfOk(req))   return QtConcurrent::run([]{ return forbidden(); });
        std::optional<SSHServer> srvOpt = tiConfSSHServers::instance()->getItemByUuid(uuid);
        if(!srvOpt) return QtConcurrent::run([]{ return errResp(QStringLiteral("server not found"), StatusCode::NotFound); });
        const SSHServer srv = *srvOpt;   // copy for the worker

        const QJsonObject b = parseBody(req);
        const QString path = b["path"].toString();
        const QString name = b["name"].toString();
        if(!validIdentifier(name))
            return QtConcurrent::run([]{ return errResp(QStringLiteral("invalid folder name"), StatusCode::BadRequest); });

        // POSIX string math: compose the absolute remote path (no local canonicalisation).
        QString parent = path.isEmpty() ? QStringLiteral("/") : path;
        while(parent.size() > 1 && parent.endsWith(QLatin1Char('/')))
            parent.chop(1);
        const QString full = (parent == QLatin1String("/")) ? ("/" + name) : (parent + "/" + name);

        // mkdir() blocks on a remote ssh call (up to ~20s); run it off the main thread.
        return QtConcurrent::run([srv, full]() -> ApiResponse {
            const sshClient::MkdirResult mr = sshClient::mkdir(srv, full);
            if(!mr.ok)
                return errResp(mr.message.isEmpty() ? QStringLiteral("remote mkdir failed") : mr.message,
                               StatusCode::BadGateway);
            QJsonObject o;
            o["ok"]   = true;
            o["path"] = full;
            return jsonResp(o);
        });
    });

    // PUT /api/scripts {path, content} ---------------------------------------
    m_dispatcher->route("/api/scripts", Method::Put, [this](const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        const QJsonObject b = parseBody(req);
        if(!saveScriptConfined(b["path"].toString(), b["content"].toString()))
            return errResp(QStringLiteral("path must be under the configured scripts directory"),
                           StatusCode::Forbidden);
        return okResp();
    });

    // POST /api/devices/partition/<uuid>/mount -------------------------------
    m_dispatcher->route("/api/devices/partition/<arg>/mount", Method::Post,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        DeviceDiskPartition part = TiBackupLib::getPartitionByUUID(uuid);
        if(part.uuid.isEmpty())
            return errResp(QStringLiteral("partition not found"), StatusCode::NotFound);
        const QJsonObject b = parseBody(req);
        tiBackupJob job;
        job.encLUKSType     = static_cast<tiBackupEncLUKS>(b["luksType"].toInt());
        job.encLUKSFilePath = b["luksFilePath"].toString();
        TiBackupLib lib;
        const QString dir = lib.mountPartition(&part, &job);
        if(dir.isEmpty())
            return errResp(QStringLiteral("mount failed"), StatusCode::InternalServerError);
        QJsonObject o;
        o["ok"]       = true;
        o["mountDir"] = dir;
        return jsonResp(o);
    });

    // POST /api/devices/partition/<uuid>/umount ------------------------------
    m_dispatcher->route("/api/devices/partition/<arg>/umount", Method::Post,
        [this](const QString &uuid, const ApiRequest &req) {
        if(!isAuthed(req)) return unauthorized();
        if(!csrfOk(req))   return forbidden();
        if(m_manager->isPartitionBusy(uuid))
            return errResp(QStringLiteral("a backup to this drive is running"), StatusCode::Conflict);
        DeviceDiskPartition part = TiBackupLib::getPartitionByUUID(uuid);
        TiBackupLib lib;
        if(!lib.umountPartition(&part))
            return errResp(QStringLiteral("could not unmount (target busy?)"), StatusCode::Conflict);
        return okResp();
    });
}
