// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <optional>

namespace chatterino::moderation_history {

constexpr int kMaxEvents = 5000;
constexpr int kMaxAgeDays = 90;

enum class Kind {
    Timeout,
    Ban,
};

struct Event {
    QString userId;
    QString login;
    QString channelId;
    QString channel;
    Kind kind = Kind::Timeout;
    QDateTime at;
    int durationSeconds = -1;
    QString reason;
    QString source;

    bool operator==(const Event &) const = default;
};

void record(Event event);
QVector<Event> lookup(const QString &userId, const QString &login);
bool isReady();
void whenReady(std::function<void()> callback);

QVector<Event> pruneEvents(QVector<Event> events, const QDateTime &now,
                           int maxEvents = kMaxEvents,
                           int maxAgeDays = kMaxAgeDays);
QByteArray eventsToJson(const QVector<Event> &events);
QVector<Event> eventsFromJson(const QByteArray &data);
bool eventsMatch(const Event &left, const Event &right);
std::optional<Event> eventFromNotice(const QString &msgId, const QString &text,
                                     const QString &channel,
                                     const QString &channelId,
                                     const QDateTime &at);

QStringList moderationHistorySelfCheck();

}  // namespace chatterino::moderation_history
