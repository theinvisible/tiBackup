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

// tibackup-web: the network-facing half of the tiBackup web UI. Runs as its own
// unprivileged user, gets its configuration from the root daemon over a local
// socket and relays API calls to it. Does not link tiBackupLib and never touches
// /etc/tibackup.

#include <QCoreApplication>
#include <QJsonObject>

#include <cstdlib>
#include <memory>

#include <sysexits.h>
#include <unistd.h>

#include "webui/backendclient.h"
#include "webui/webfrontend.h"

int main(int argc, char *argv[])
{
    if(::geteuid() == 0)
    {
        qCritical("tibackup-web must not run as root; start it via the tibackup-web service");
        return EXIT_FAILURE;
    }

    QCoreApplication a(argc, argv);

    BackendClient backend;
    std::unique_ptr<WebFrontend> web;

    QObject::connect(&backend, &BackendClient::ready, &a, [&](const QJsonObject &hello) {
        web = std::make_unique<WebFrontend>(&backend, hello);
        // EX_CONFIG tells systemd not to retry (RestartPreventExitStatus=).
        switch(web->listen())
        {
        case WebFrontend::ListenResult::Ok:            break;
        case WebFrontend::ListenResult::Failed:        QCoreApplication::exit(EXIT_FAILURE); break;
        case WebFrontend::ListenResult::Misconfigured: QCoreApplication::exit(EX_CONFIG); break;
        }
    });

    // Do not try to reconnect: port, certificate or version may have changed with
    // the daemon. The service manager restarts us and we begin from scratch.
    QObject::connect(&backend, &BackendClient::lost, &a, [](const QString &reason) {
        qWarning("%s, exiting", qPrintable(reason));
        QCoreApplication::exit(EXIT_FAILURE);
    });

    backend.start();
    return a.exec();
}
