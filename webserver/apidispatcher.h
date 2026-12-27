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

#ifndef APIDISPATCHER_H
#define APIDISPATCHER_H

#include <QFuture>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <type_traits>
#include <utility>

#include "webserver/apitypes.h"

// Minimal request router for the daemon's API. Patterns are literal segments plus
// "<arg>" placeholders, e.g. "/api/jobs/<arg>/start"; each placeholder matches one
// non-empty segment and is handed to the handler percent-decoded.
//
// A handler takes the placeholders as QStrings, optionally followed by the
// request, and returns ApiResponse or QFuture<ApiResponse>. Futures are for
// handlers that block (PBS/SSH/SMTP); their reply is delivered on this object's
// thread.
class ApiDispatcher : public QObject
{
    Q_OBJECT
public:
    using Reply = std::function<void(const ApiResponse &)>;

    using QObject::QObject;

    template <typename F>
    void route(const QString &pattern, ApiMethod method, F handler)
    {
        add(pattern, method, [this, handler = std::move(handler)]
            (const QStringList &a, const ApiRequest &req, const Reply &reply) mutable {
            if constexpr(std::is_invocable_v<F &>)
                finish(handler(), reply);
            else if constexpr(std::is_invocable_v<F &, const ApiRequest &>)
                finish(handler(req), reply);
            else if constexpr(std::is_invocable_v<F &, const QString &, const ApiRequest &>)
                finish(handler(a.at(0), req), reply);
            else
                finish(handler(a.at(0), a.at(1), req), reply);
        });
    }

    // Read-only routes that do not spell out their method.
    template <typename F>
    void route(const QString &pattern, F handler)
    {
        route(pattern, ApiMethod::Get, std::move(handler));
    }

    // Calls reply exactly once, either synchronously or later on this thread.
    void dispatch(const ApiRequest &req, const Reply &reply);

private:
    using Handler = std::function<void(const QStringList &, const ApiRequest &, const Reply &)>;

    struct Route
    {
        QStringList segments;
        ApiMethod   method;
        Handler     handler;
    };

    void add(const QString &pattern, ApiMethod method, Handler handler);

    void finish(const ApiResponse &resp, const Reply &reply) { reply(resp); }
    void finish(QFuture<ApiResponse> future, const Reply &reply);

    QList<Route> m_routes;
};

#endif // APIDISPATCHER_H
