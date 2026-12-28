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

#include "webserver/auth/setupcode.h"

#include <QFile>
#include <QFileInfo>
#include <QRandomGenerator>
#include <QTemporaryFile>

#include <cerrno>

#include <unistd.h>

#include "config.h"
#include "ticonf.h"

namespace {

constexpr char kAlphabet[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";   // no 0/O, 1/I/L
constexpr int  kGroups = 3, kGroupSize = 4;                       // 31^12, about 59 bits

// Next to main.conf, in a directory that only root can enter. Not a key in main.conf:
// that has no way to create a value only if there is none yet.
QString filePath()
{
    return QFileInfo(tibackup_config::mainConfigFile()).absolutePath() + QStringLiteral("/setup-code");
}

QString normalized(const QString &s)
{
    QString out;
    for(const QChar c : s)
        if(!c.isSpace() && c != QLatin1Char('-'))
            out += c.toUpper();
    return out;
}

} // namespace

QString setupcode::generate()
{
    QString code;
    for(int i = 0; i < kGroups * kGroupSize; ++i)
    {
        if(i > 0 && i % kGroupSize == 0)
            code += QLatin1Char('-');
        code += QLatin1Char(kAlphabet[QRandomGenerator::system()->bounded(int(sizeof(kAlphabet)) - 1)]);
    }
    return code;
}

QString setupcode::pending(tiConfMain &cfg)
{
    if(!cfg.getValue("web/passhash").toString().isEmpty())
        return QString();
    QFile f(filePath());
    return f.open(QIODevice::ReadOnly) ? QString::fromLatin1(f.read(64)).trimmed() : QString();
}

QString setupcode::ensure(tiConfMain &cfg)
{
    if(!cfg.getValue("web/passhash").toString().isEmpty())
        return QString();
    if(const QString code = pending(cfg); !code.isEmpty())
        return code;

    // The package installation starts the daemon and calls `tiBackup --setup-code` at the
    // same moment, and the code that was shown has to be the one that works. So write a
    // complete file first and then link it: that fails if somebody else was faster.
    QTemporaryFile tmp(filePath() + QStringLiteral(".XXXXXX"));   // mode 0600
    const QByteArray data = generate().toLatin1() + '\n';
    if(!tmp.open() || tmp.write(data) != data.size() || !tmp.flush())
        return QString();
    if(::link(QFile::encodeName(tmp.fileName()).constData(), QFile::encodeName(filePath()).constData()) != 0 &&
       errno != EEXIST)
        return QString();
    return pending(cfg);
}

void setupcode::clear()
{
    QFile::remove(filePath());
}

bool setupcode::matches(const QString &input, const QString &expected)
{
    const QString a = normalized(input), b = normalized(expected);
    if(b.isEmpty() || a.size() != b.size())
        return false;
    ushort diff = 0;   // constant time
    for(qsizetype i = 0; i < a.size(); ++i)
        diff |= a.at(i).unicode() ^ b.at(i).unicode();
    return diff == 0;
}
