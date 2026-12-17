// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVector>

#include <optional>

namespace chatterino::public_logs {

/// One month of logs.ivr.fi history. Months are ordered newest first.
struct Month {
    int year = 0;
    int month = 0;

    bool operator==(const Month &) const = default;
};

/// A chat line from the public log JSON (`type` 1 / PRIVMSG).
struct ChatLine {
    QString id;
    QString login;
    QString displayName;
    QString userId;
    QString text;
    QString color;
    QString badges;
    QDateTime sentAt;
};

/// A CLEARCHAT line for this user, included in the same user-log response.
struct ModLine {
    QString login;
    QString userId;
    QString channel;
    QString channelId;
    QDateTime at;
    bool isBan = false;
    int durationSeconds = 0;
    /// Twitch `ban-reason` tag, when the archive included it.
    QString reason;
};

struct Page {
    /// API order. `reverse=true` responses are newest first.
    QVector<ChatLine> messages;
    QVector<ModLine> moderation;
    /// Objects in the JSON array, including lines that are not chat.
    int returned = 0;
    /// Identity of the first object, used to notice a stuck offset.
    QString edge;
};

std::optional<QVector<Month>> parseMonthList(const QByteArray &data,
                                             QString *error = nullptr);
std::optional<Page> parseMessagePage(const QByteArray &data,
                                     QString *error = nullptr);

/// Sample checks against the logs.ivr.fi JSON shape. Empty means success.
QStringList publicLogParseSelfCheck();

}  // namespace chatterino::public_logs
