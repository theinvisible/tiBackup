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

#ifndef WEBCONFIG_H
#define WEBCONFIG_H

#include <QString>

// Where and how the web UI is served (the web/* keys of main.conf plus defaults).
struct WebConfig
{
    QString bind;
    int     port = 8877;
    QString docroot;
    QString tlsCert;   // paths
    QString tlsKey;

    bool tls() const { return !tlsCert.isEmpty() && !tlsKey.isEmpty(); }

    // Address for a browser. With a wildcard bind address the name of this host.
    QString url() const;
};

WebConfig readWebConfig();

#endif // WEBCONFIG_H
