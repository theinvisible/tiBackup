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

#include <QCoreApplication>
#include <QStringList>
#include <QProcess>
#include <QFile>

#include <sys/stat.h>   // umask

#include <ticonf.h>
#include <diskmain.h>
#include "config.h"
#include "logging.h"
#include "webserver/ipcserver.h"
#include "webserver/auth/passwordhash.h"
#include "webserver/auth/setupcode.h"
#include "webserver/webconfig.h"

// Headless provisioning of the web admin password: `tiBackup --set-web-password`
// (run as root). Reads the new password from stdin and stores a salted hash in
// /etc/tibackup/main.conf, then exits without starting the daemon.
static int setWebPassword()
{
    QTextStream err(stderr);
    QTextStream in(stdin);

    err << "Enter new tiBackup web admin password: ";
    err.flush();
    const QString pw = in.readLine();

    if(pw.size() < 8)
    {
        err << "Password must be at least 8 characters.\n";
        return 1;
    }

    tiConfMain cfg;
    const QByteArray salt = passwordhash::generateSalt();
    cfg.setValue("web/salt", QString::fromLatin1(salt));
    cfg.setValue("web/passhash", passwordhash::hash(pw, salt));
    cfg.sync();
    setupcode::clear();

    err << "Web admin password updated.\n";
    return 0;
}

// Show what is needed for the first-run setup in the browser: `tiBackup --setup-code`
// (run as root; the package postinst calls it, too). Works whether or not the daemon is
// running. Prints nothing to stdout once a password is set.
static int showSetupCode()
{
    QTextStream out(stdout);
    QTextStream err(stderr);

    tiConfMain cfg;
    if(!cfg.isValid())
    {
        err << "Cannot access " << tibackup_config::mainConfigFile() << ", please run this as root.\n";
        return 1;
    }
    if(!cfg.getValue("web/passhash").toString().isEmpty())
    {
        err << "The web admin password is already set, no setup code is needed. "
               "To change it: tiBackup --set-web-password\n";
        return 0;
    }
    const QString code = setupcode::ensure(cfg);
    if(code.isEmpty())
    {
        err << "Could not save a setup code next to " << tibackup_config::mainConfigFile() << ".\n";
        return 1;
    }
    out << "tiBackup: set the admin password in the web UI to finish the installation.\n"
        << "  Address:    " << readWebConfig().url() << "\n"
        << "  Setup code: " << code << "\n";
    return 0;
}

// Regenerate the self-signed web-UI certificate: `tiBackup --regenerate-web-cert`
// (run as root). Delegates to the shared generator (also used by the package
// postinst) with --force and exits without starting the daemon. Useful after a
// hostname change or to renew the cert; restart tibackup-web afterwards to load it
// (that does not touch the daemon or a running backup).
static int regenerateWebCert()
{
    QTextStream err(stderr);
    const QString gen = QStringLiteral("/usr/lib/tibackup/gen-web-cert");
    if(!QFile::exists(gen))
    {
        err << "Certificate generator " << gen << " not found (is the tibackup package installed?).\n";
        return 1;
    }

    QProcess p;
    p.setProcessChannelMode(QProcess::ForwardedChannels);
    p.start(gen, QStringList() << QStringLiteral("--force"));
    p.waitForStarted(-1);
    p.waitForFinished(-1);
    if(p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0)
    {
        err << "Web certificate regeneration failed.\n";
        return 1;
    }

    err << "Restart the web UI to apply the new certificate: systemctl restart tibackup-web\n";
    return 0;
}

int main(int argc, char *argv[])
{
    // This daemon runs as root and writes secrets (the web password hash, PBS/SMTP
    // credentials) plus backup data. Force a private umask so every file/dir it
    // creates is root-only by default (0600/0700) instead of inheriting a lax
    // system umask that would leave config and logs world-readable.
    umask(077);

    // Seed the debug gate from config before installing the handler so early
    // messages already honour it; the web UI updates it live afterwards.
    {
        tiConfMain cfg;
        tibackup::setDebugLogging(cfg.getValue("main/debug").toBool());
    }
    qInstallMessageHandler(tibackup::logMessageOutput);

    qRegisterMetaType<DeviceDiskPartition>("DeviceDiskPartition");
    // Needed so DeviceDisk can be marshalled across the disk-watcher -> main
    // thread queued connection (hotplug add/remove). Without it Qt drops the call.
    qRegisterMetaType<DeviceDisk>("DeviceDisk");

    QCoreApplication a(argc, argv);

    if(a.arguments().contains(QStringLiteral("--set-web-password")))
        return setWebPassword();

    if(a.arguments().contains(QStringLiteral("--setup-code")))
        return showSetupCode();

    if(a.arguments().contains(QStringLiteral("--regenerate-web-cert")))
        return regenerateWebCert();

    // Fatal config check happens HERE (main may legitimately exit non-zero), not
    // inside tiConfMain's ctor - a library must not exit() the host process. If
    // the main config could not be created/read, refuse to start rather than run
    // the daemon against empty defaults.
    {
        tiConfMain cfg;
        if(!cfg.isValid())
        {
            qCritical() << "tiBackup: main configuration unusable at" << tibackup_config::mainConfigFile()
                        << "- refusing to start.";
            return EXIT_FAILURE;
        }
    }

    // DiskMain owns the backupManager that the scheduler/hotplug paths use; the
    // web UI drives manual backups and live status from that SAME instance. The
    // network side of the UI is a separate, unprivileged process (tibackup-web)
    // that talks to the IpcServer over a local socket.
    DiskMain observer;
    IpcServer web(observer.getManager());

    return a.exec();
}

