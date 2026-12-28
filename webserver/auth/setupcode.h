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

#ifndef SETUPCODE_H
#define SETUPCODE_H

#include <QString>

class tiConfMain;

// One-time code that protects the first-run setup, i.e. setting the first admin
// password over the network: a new installation listens on all interfaces, so without
// it whoever comes first would own the machine. The code lives in the file setup-code next
// to main.conf, which only root can read, and is gone once a password is set.
namespace setupcode {

// The pending code; creates one if none exists yet. Empty if a password is already set
// (no setup, no code) or if it cannot be written.
QString ensure(tiConfMain &cfg);

// The pending code without creating one.
QString pending(tiConfMain &cfg);

// Call after a password was set.
void clear();

// Ignores case, blanks and dashes. An empty `expected` never matches.
bool matches(const QString &input, const QString &expected);

// E.g. "K7QM-2XPD-9FHT", without characters that are easily mixed up.
QString generate();

} // namespace setupcode

#endif // SETUPCODE_H
