// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "providers/twitch/PublicLogParse.hpp"

#include <functional>

namespace chatterino::public_logs {

/// logs.ivr.fi (rustlog / justlog). Checked December 2026:
///   GET /list?channel=&user=  -> {"availableLogs":[{"year":"2026","month":"12"}]}
///   GET /channel/{channel}/user/{user}/{year}/{month}?json=1&limit=&offset=&reverse=
///   404 when the channel or user is not logged.
/// CLEARCHAT lines for that user are included in the same JSON (`type` 2).

constexpr int kPageLimit = 50;

enum class Status {
    Ok,
    NotLogged,
    Failed,
};

using MonthsCallback = std::function<void(QVector<Month>)>;
using PageCallback = std::function<void(Page)>;
using ErrorCallback = std::function<void(Status, QString)>;

void loadMonths(const QString &channel, const QString &user,
                MonthsCallback onSuccess, ErrorCallback onError);
void loadPage(const QString &channel, const QString &user, Month month,
              int offset, int limit, bool newestFirst, PageCallback onSuccess,
              ErrorCallback onError);

}  // namespace chatterino::public_logs
