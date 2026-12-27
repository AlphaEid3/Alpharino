// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/ModerationHistory.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>

namespace chatterino::moderation_history {
namespace {

QString cleanLogin(QString login)
{
    login = login.trimmed();
    while (login.startsWith(QLatin1Char(':')))
    {
        login.remove(0, 1);
    }
    return login.trimmed().toLower();
}

QString takeReason(QString *text)
{
    const auto marker = QStringLiteral("reason:");
    const auto index = text->toLower().indexOf(marker);
    if (index < 0)
    {
        return {};
    }
    auto reason = text->mid(index + marker.size()).trimmed();
    *text = text->left(index).trimmed();
    while (text->endsWith(QLatin1Char('.')))
    {
        text->chop(1);
        *text = text->trimmed();
    }
    reason.truncate(200);
    return reason;
}

int parseDurationSeconds(QStringView rest)
{
    rest = rest.trimmed();
    int digits = 0;
    while (digits < rest.size() && rest.at(digits).isDigit())
    {
        ++digits;
    }
    if (digits == 0)
    {
        return -1;
    }
    bool ok = false;
    const auto count = rest.first(digits).toInt(&ok);
    if (!ok || count < 0)
    {
        return -1;
    }
    const auto unit = rest.mid(digits).trimmed().toString().toLower();
    if (unit.startsWith(QStringLiteral("hour")))
    {
        return count * 3600;
    }
    if (unit.startsWith(QStringLiteral("minute")))
    {
        return count * 60;
    }
    if (unit.startsWith(QStringLiteral("day")))
    {
        return count * 86400;
    }
    if (unit.startsWith(QStringLiteral("week")))
    {
        return count * 604800;
    }
    return count;
}

bool sameIdentity(const QString &leftId, const QString &leftName,
                  const QString &rightId, const QString &rightName)
{
    if (!leftId.isEmpty() && !rightId.isEmpty())
    {
        return leftId == rightId;
    }
    return !leftName.isEmpty() &&
           leftName.compare(rightName, Qt::CaseInsensitive) == 0;
}

QString kindText(Kind kind)
{
    return kind == Kind::Ban ? QStringLiteral("ban")
                             : QStringLiteral("timeout");
}

Kind kindFromText(const QString &text)
{
    return text == QStringLiteral("ban") ? Kind::Ban : Kind::Timeout;
}

}  // namespace

QVector<Event> pruneEvents(QVector<Event> events, const QDateTime &now,
                           int maxEvents, int maxAgeDays)
{
    const auto cutoff = now.addDays(-std::max(maxAgeDays, 0));
    events.erase(std::remove_if(events.begin(), events.end(),
                                [&](const Event &event) {
                                    return !event.at.isValid() ||
                                           event.at < cutoff;
                                }),
                 events.end());
    std::sort(events.begin(), events.end(),
              [](const Event &left, const Event &right) {
                  return left.at < right.at;
              });
    if (maxEvents >= 0 && events.size() > maxEvents)
    {
        events.erase(events.begin(),
                     events.begin() + (events.size() - maxEvents));
    }
    return events;
}

QByteArray eventsToJson(const QVector<Event> &events)
{
    QJsonArray rows;
    for (const auto &event : events)
    {
        QJsonObject object;
        object.insert(QStringLiteral("userId"), event.userId);
        object.insert(QStringLiteral("login"), event.login);
        object.insert(QStringLiteral("channelId"), event.channelId);
        object.insert(QStringLiteral("channel"), event.channel);
        object.insert(QStringLiteral("kind"), kindText(event.kind));
        object.insert(QStringLiteral("at"),
                      event.at.toUTC().toString(Qt::ISODateWithMs));
        if (event.durationSeconds > 0)
        {
            object.insert(QStringLiteral("duration"), event.durationSeconds);
        }
        if (!event.reason.isEmpty())
        {
            object.insert(QStringLiteral("reason"), event.reason);
        }
        object.insert(QStringLiteral("source"), event.source);
        rows.push_back(object);
    }
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("events"), rows);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QVector<Event> eventsFromJson(const QByteArray &data)
{
    const auto document = QJsonDocument::fromJson(data);
    if (!document.isObject())
    {
        return {};
    }
    QVector<Event> events;
    for (const auto &value :
         document.object().value(QStringLiteral("events")).toArray())
    {
        if (!value.isObject())
        {
            continue;
        }
        const auto object = value.toObject();
        Event event;
        event.userId = object.value(QStringLiteral("userId")).toString();
        event.login =
            cleanLogin(object.value(QStringLiteral("login")).toString());
        event.channelId = object.value(QStringLiteral("channelId")).toString();
        event.channel =
            cleanLogin(object.value(QStringLiteral("channel")).toString());
        event.kind =
            kindFromText(object.value(QStringLiteral("kind")).toString());
        event.at = QDateTime::fromString(
            object.value(QStringLiteral("at")).toString(), Qt::ISODateWithMs);
        if (!event.at.isValid())
        {
            event.at = QDateTime::fromString(
                object.value(QStringLiteral("at")).toString(), Qt::ISODate);
        }
        event.durationSeconds =
            object.value(QStringLiteral("duration")).toInt(-1);
        event.reason = object.value(QStringLiteral("reason")).toString();
        event.source = object.value(QStringLiteral("source")).toString();
        if (event.login.isEmpty() || event.channel.isEmpty() ||
            !event.at.isValid())
        {
            continue;
        }
        events.push_back(std::move(event));
    }
    return events;
}

bool eventsMatch(const Event &left, const Event &right)
{
    if (left.kind != right.kind || !left.at.isValid() || !right.at.isValid())
    {
        return false;
    }
    if (left.at.toSecsSinceEpoch() != right.at.toSecsSinceEpoch())
    {
        return false;
    }
    if (!sameIdentity(left.userId, left.login, right.userId, right.login))
    {
        return false;
    }
    if (!sameIdentity(left.channelId, left.channel, right.channelId,
                      right.channel))
    {
        return false;
    }
    if (left.kind == Kind::Timeout && left.durationSeconds > 0 &&
        right.durationSeconds > 0 &&
        left.durationSeconds != right.durationSeconds)
    {
        return false;
    }
    return true;
}

std::optional<Event> eventFromNotice(const QString &msgId, const QString &text,
                                     const QString &channel,
                                     const QString &channelId,
                                     const QDateTime &at)
{
    const auto id = msgId.trimmed().toLower();
    const bool timeout = id == QStringLiteral("timeout_success");
    const bool ban = id == QStringLiteral("ban_success");
    if ((!timeout && !ban) || !at.isValid())
    {
        return std::nullopt;
    }

    auto body = text.trimmed();
    auto reason = takeReason(&body);
    body = body.trimmed();
    while (body.endsWith(QLatin1Char('.')))
    {
        body.chop(1);
        body = body.trimmed();
    }

    Event event;
    event.kind = ban ? Kind::Ban : Kind::Timeout;
    event.channel = cleanLogin(channel);
    event.channelId = channelId.trimmed();
    event.at = at.toUTC();
    event.reason = reason;
    event.source = QStringLiteral("notice");
    if (event.channel.isEmpty())
    {
        return std::nullopt;
    }

    const auto lowered = body.toLower();
    if (timeout)
    {
        const auto older = QStringLiteral(" has been timed out for ");
        const auto newer = QStringLiteral("you have timed out ");
        if (const auto index = lowered.indexOf(older); index > 0)
        {
            event.login = cleanLogin(body.left(index));
            event.durationSeconds = parseDurationSeconds(
                QStringView(body).mid(index + older.size()));
        }
        else if (lowered.startsWith(newer))
        {
            const auto rest = body.mid(newer.size());
            const auto forMarker = QStringLiteral(" for ");
            const auto forIndex = rest.toLower().indexOf(forMarker);
            if (forIndex <= 0)
            {
                return std::nullopt;
            }
            event.login = cleanLogin(rest.left(forIndex));
            event.durationSeconds = parseDurationSeconds(
                QStringView(rest).mid(forIndex + forMarker.size()));
        }
        else
        {
            return std::nullopt;
        }
        if (event.login.isEmpty() || event.durationSeconds <= 0)
        {
            return std::nullopt;
        }
        return event;
    }

    const auto older = QStringLiteral(" is now banned");
    const auto newer = QStringLiteral("you have banned ");
    if (const auto index = lowered.indexOf(older); index > 0)
    {
        event.login = cleanLogin(body.left(index));
    }
    else if (lowered.startsWith(newer))
    {
        auto name = body.mid(newer.size());
        const auto from = name.toLower().indexOf(QStringLiteral(" from "));
        if (from > 0)
        {
            name = name.left(from);
        }
        event.login = cleanLogin(name);
    }
    else
    {
        return std::nullopt;
    }
    if (event.login.isEmpty())
    {
        return std::nullopt;
    }
    event.durationSeconds = -1;
    return event;
}

QStringList moderationHistorySelfCheck()
{
    QStringList failures;
    const auto fail = [&](const QString &message) {
        failures.push_back(message);
    };
    const auto at = QDateTime::fromString(
        QStringLiteral("2026-12-01T12:00:00Z"), Qt::ISODate);

    {
        const auto timeout = eventFromNotice(
            QStringLiteral("timeout_success"),
            QStringLiteral(
                "pajlada has been timed out for 10 minutes. Reason: spam"),
            QStringLiteral("forsen"), QStringLiteral("22484632"), at);
        if (!timeout || timeout->login != QStringLiteral("pajlada") ||
            timeout->durationSeconds != 600 ||
            timeout->reason != QStringLiteral("spam") ||
            timeout->kind != Kind::Timeout)
        {
            fail(QStringLiteral("timeout notice"));
        }
        const auto newer = eventFromNotice(
            QStringLiteral("timeout_success"),
            QStringLiteral("You have timed out pajlada for 600 seconds."),
            QStringLiteral("Forsen"), QStringLiteral("22484632"), at);
        if (!newer || !eventsMatch(*timeout, *newer))
        {
            fail(QStringLiteral("newer timeout notice should match"));
        }
        else if (newer->reason.isEmpty() && timeout->reason.isEmpty())
        {
            fail(QStringLiteral("reason was dropped"));
        }
    }

    {
        const auto ban = eventFromNotice(
            QStringLiteral("ban_success"),
            QStringLiteral("pajlada is now banned from this channel."),
            QStringLiteral("xqc"), QStringLiteral("71092938"), at);
        if (!ban || ban->kind != Kind::Ban ||
            ban->login != QStringLiteral("pajlada") ||
            ban->channel != QStringLiteral("xqc"))
        {
            fail(QStringLiteral("ban notice"));
        }
    }

    if (eventFromNotice(QStringLiteral("msg_timedout"),
                        QStringLiteral("You are timed out for 10 seconds."),
                        QStringLiteral("forsen"), {}, at))
    {
        fail(QStringLiteral("self-timeout notice should be ignored"));
    }

    {
        Event recent;
        recent.login = QStringLiteral("a");
        recent.channel = QStringLiteral("b");
        recent.at = at;
        Event stale = recent;
        stale.at = at.addDays(-100);
        auto pruned = pruneEvents({stale, recent}, at, 5000, 90);
        if (pruned.size() != 1 || pruned.at(0).at != recent.at)
        {
            fail(QStringLiteral("prune should drop events older than 90 days"));
        }
        Event extra = recent;
        extra.at = at.addSecs(1);
        Event extra2 = recent;
        extra2.at = at.addSecs(2);
        pruned = pruneEvents({recent, extra, extra2}, at, 2, 90);
        if (pruned.size() != 2 || pruned.front().at != extra.at)
        {
            fail(QStringLiteral("prune should keep the newest events"));
        }
    }

    {
        Event event;
        event.userId = QStringLiteral("11148817");
        event.login = QStringLiteral("pajlada");
        event.channelId = QStringLiteral("22484632");
        event.channel = QStringLiteral("forsen");
        event.kind = Kind::Timeout;
        event.at = at;
        event.durationSeconds = 60;
        event.reason = QStringLiteral("spam");
        event.source = QStringLiteral("live");
        const auto loaded = eventsFromJson(eventsToJson({event}));
        if (loaded.size() != 1 || loaded.at(0) != event)
        {
            fail(QStringLiteral("json roundtrip"));
        }
    }

    return failures;
}

}  // namespace chatterino::moderation_history
