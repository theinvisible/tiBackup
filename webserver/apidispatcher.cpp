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

#include "webserver/apidispatcher.h"

#include <QUrl>

namespace {

const QString kPlaceholder = QStringLiteral("<arg>");

ApiResponse error(const char *msg, ApiStatus status)
{
    ApiResponse r;
    r.body   = QByteArray("{\"error\":\"") + msg + "\"}";
    r.status = status;
    return r;
}

} // namespace

void ApiDispatcher::add(const QString &pattern, ApiMethod method, Handler handler)
{
    m_routes.append({ pattern.split(QLatin1Char('/')), method, std::move(handler) });
}

void ApiDispatcher::dispatch(const ApiRequest &req, const Reply &reply)
{
    // Split BEFORE decoding so an encoded slash cannot change the route. A segment
    // that decodes to something with a separator or NUL in it has no legitimate use
    // here (arguments become file names and URL parts), so it never matches.
    QStringList segments = req.path.split(QLatin1Char('/'));
    for(QString &s : segments)
    {
        s = QUrl::fromPercentEncoding(s.toUtf8());
        if(s.contains(QLatin1Char('/')) || s.contains(QChar(u'\0')))
        {
            reply(error("not found", ApiStatus::NotFound));
            return;
        }
    }

    bool pathKnown = false;
    for(const Route &r : std::as_const(m_routes))
    {
        if(r.segments.size() != segments.size())
            continue;

        QStringList args;
        bool match = true;
        for(qsizetype i = 0; i < segments.size() && match; ++i)
        {
            if(r.segments.at(i) == kPlaceholder)
            {
                match = !segments.at(i).isEmpty();
                args << segments.at(i);
            }
            else
            {
                match = r.segments.at(i) == segments.at(i);
            }
        }
        if(!match)
            continue;

        pathKnown = true;
        if(r.method == req.method)
        {
            r.handler(args, req, reply);
            return;
        }
    }

    reply(pathKnown ? error("method not allowed", ApiStatus::MethodNotAllowed)
                    : error("not found", ApiStatus::NotFound));
}

void ApiDispatcher::finish(QFuture<ApiResponse> future, const Reply &reply)
{
    future.then(this, [reply](const ApiResponse &resp) { reply(resp); })
          .onFailed(this, [reply]() { reply(error("internal error", ApiStatus::InternalServerError)); });
}
