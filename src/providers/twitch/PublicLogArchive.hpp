// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/twitch/PublicLogParse.hpp"

#include <functional>
#include <optional>

class QString;

namespace chatterino::public_logs {

/// Justlog / rustlog archives. Checked 2026-12-15.
/// Each one speaks the same API:
///   GET /channel/{channel}                         303/302/200 if it logs it
///   GET /list?channel=&user=  (or &userid=)        {"availableLogs":[...]}
///   GET /channel/{channel}/user/{user}/{year}/{month}?json=1
///   GET /channel/{channel}/userid/{id}/{year}/{month}?json=1
/// Order is the fallback order. The first archive that actually logs the
/// channel is used. Add or remove a row here when an instance changes.
struct Archive {
    QString id;
    QString baseUrl;
};

const QVector<Archive> &archives();

constexpr int kPageLimit = 50;

enum class Status {
    Ok,
    /// No archive in `archives()` logs this channel.
    NotLogged,
    Failed,
};

using MonthsCallback = std::function<void(QVector<Month>)>;
using PageCallback = std::function<void(Page)>;
using ErrorCallback = std::function<void(Status, QString)>;
using OldestCallback = std::function<void(std::optional<ChatLine>)>;

void loadMonths(const QString &channel, const QString &user,
                MonthsCallback onSuccess, ErrorCallback onError);
void loadMonths(const QString &channel, const QString &user,
                const QString &userId, MonthsCallback onSuccess,
                ErrorCallback onError);
void loadPage(const QString &channel, const QString &user, Month month,
              int offset, int limit, bool newestFirst, PageCallback onSuccess,
              ErrorCallback onError);

/// Oldest PRIVMSG for this user, walking back from the oldest logged month
/// and trying the next archive when the first one has no lines.
void loadOldestMessage(const QString &channel, const QString &user,
                       const QString &userId, OldestCallback onFound,
                       ErrorCallback onError);

}  // namespace chatterino::public_logs
