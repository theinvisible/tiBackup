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

#include "webserver/webconfig.h"

#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QSysInfo>

#include "config.h"
#include "ticonf.h"

QString WebConfig::url() const
{
    const QHostAddress addr(bind);
    QString host = bind;
    if(addr == QHostAddress(QHostAddress::AnyIPv4) || addr == QHostAddress(QHostAddress::AnyIPv6) ||
       addr == QHostAddress(QHostAddress::Any))
        host = QSysInfo::machineHostName();
    else if(bind.contains(QLatin1Char(':')))
        host = QLatin1Char('[') + bind + QLatin1Char(']');
    return QStringLiteral("%1://%2:%3/").arg(tls() ? QStringLiteral("https") : QStringLiteral("http"), host).arg(port);
}

WebConfig readWebConfig()
{
    tiConfMain cfg;
    WebConfig w;

    w.docroot = cfg.getValue("web/docroot").toString();
    if(w.docroot.isEmpty())
        w.docroot = QStringLiteral("/var/lib/tibackup/www");

    w.bind = cfg.getValue("web/bind").toString();
    if(w.bind.isEmpty())
        w.bind = QStringLiteral("127.0.0.1");

    bool ok = false;
    const int port = static_cast<int>(cfg.getValue("web/port").toUInt(&ok) & 0xFFFF);
    if(ok && port != 0)
        w.port = port;

    // Dev/CI test overrides (only honoured when the env var is set), so the web UI
    // can be exercised without editing the root-owned /etc/tibackup/main.conf.
    if(qEnvironmentVariableIsSet("TIBACKUP_WEB_DOCROOT"))
        w.docroot = qEnvironmentVariable("TIBACKUP_WEB_DOCROOT");
    if(qEnvironmentVariableIsSet("TIBACKUP_WEB_PORT"))
        w.port = static_cast<int>(qEnvironmentVariable("TIBACKUP_WEB_PORT").toUInt() & 0xFFFF);

    w.tlsCert = cfg.getValue("web/tls_cert").toString();
    w.tlsKey  = cfg.getValue("web/tls_key").toString();

    // If no explicit cert/key are configured, fall back to the auto-generated
    // self-signed pair under <config-dir>/pki (created by the package postinst or
    // `tiBackup --regenerate-web-cert`). Only when BOTH files are actually present;
    // explicit web/tls_cert + web/tls_key take precedence.
    if(w.tlsCert.isEmpty() && w.tlsKey.isEmpty())
    {
        const QString confDir = QFileInfo(tibackup_config::mainConfigFile()).absolutePath();
        const QString defCert = confDir + QStringLiteral("/pki/tibackup-web.pem");
        const QString defKey  = confDir + QStringLiteral("/pki/tibackup-web.key");
        if(QFile::exists(defCert) && QFile::exists(defKey))
        {
            w.tlsCert = defCert;
            w.tlsKey  = defKey;
        }
    }
    return w;
}
