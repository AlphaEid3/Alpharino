// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/PublicLogParse.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <algorithm>

namespace chatterino::public_logs {
namespace {

std::optional<int> jsonInt(const QJsonValue &value)
{
    if (value.isDouble())
    {
        const auto number = value.toDouble();
        if (number >= 1 && number <= 3000)
        {
            return static_cast<int>(number);
        }
    }
    if (value.isString())
    {
        bool ok = false;
        const auto number = value.toString().toInt(&ok);
        if (ok)
        {
            return number;
        }
    }
    return std::nullopt;
}

QString tagText(const QJsonObject &tags, const char *key)
{
    return tags.value(QLatin1String(key)).toString();
}

QString cleanName(QString name)
{
    name = name.trimmed();
    while (name.startsWith(QLatin1Char(':')))
    {
        name.remove(0, 1);
    }
    return name.trimmed();
}

QDateTime parseTimestamp(const QString &value)
{
    auto timestamp = QDateTime::fromString(value, Qt::ISODateWithMs);
    if (!timestamp.isValid())
    {
        timestamp = QDateTime::fromString(value, Qt::ISODate);
    }
    if (timestamp.isValid() && timestamp.timeSpec() == Qt::LocalTime)
    {
        timestamp.setTimeSpec(Qt::UTC);
    }
    return timestamp;
}

QString fallbackId(const QString &channel, const QString &login,
                   const QDateTime &sentAt, const QString &text)
{
    return QStringLiteral("publog-%1-%2-%3-%4")
        .arg(channel, login)
        .arg(sentAt.toMSecsSinceEpoch())
        .arg(qHash(text));
}

}  // namespace

std::optional<QVector<Month>> parseMonthList(const QByteArray &data,
                                             QString *error)
{
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
    {
        if (error != nullptr)
        {
            *error = QStringLiteral("The log index returned invalid data.");
        }
        return std::nullopt;
    }

    const auto value = document.object().value(QStringLiteral("availableLogs"));
    if (!value.isArray())
    {
        if (error != nullptr)
        {
            *error = QStringLiteral("The log index returned invalid data.");
        }
        return std::nullopt;
    }

    QVector<Month> months;
    for (const auto &entry : value.toArray())
    {
        if (!entry.isObject())
        {
            continue;
        }
        const auto object = entry.toObject();
        const auto year = jsonInt(object.value(QStringLiteral("year")));
        const auto month = jsonInt(object.value(QStringLiteral("month")));
        if (!year || !month || *year < 2000 || *year > 2200 || *month < 1 ||
            *month > 12)
        {
            continue;
        }
        months.push_back(Month{*year, *month});
    }

    std::sort(months.begin(), months.end(),
              [](const Month &left, const Month &right) {
                  if (left.year != right.year)
                  {
                      return left.year > right.year;
                  }
                  return left.month > right.month;
              });
    months.erase(std::unique(months.begin(), months.end()), months.end());
    return months;
}

std::optional<Page> parseMessagePage(const QByteArray &data, QString *error)
{
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(data, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
    {
        if (error != nullptr)
        {
            *error = QStringLiteral("The log service returned invalid data.");
        }
        return std::nullopt;
    }

    const auto value = document.object().value(QStringLiteral("messages"));
    if (!value.isArray())
    {
        if (error != nullptr)
        {
            *error = QStringLiteral("The log service returned invalid data.");
        }
        return std::nullopt;
    }

    const auto rows = value.toArray();
    Page page;
    page.returned = static_cast<int>(rows.size());
    page.messages.reserve(rows.size());

    bool first = true;
    for (const auto &rowValue : rows)
    {
        if (!rowValue.isObject())
        {
            continue;
        }
        const auto row = rowValue.toObject();
        const auto tags = row.value(QStringLiteral("tags")).toObject();
        const auto raw = row.value(QStringLiteral("raw")).toString();
        const auto type = row.value(QStringLiteral("type")).toInt(-1);
        const auto sentAt =
            parseTimestamp(row.value(QStringLiteral("timestamp")).toString());
        auto login =
            cleanName(row.value(QStringLiteral("username")).toString());
        if (login.isEmpty())
        {
            login = cleanName(tagText(tags, "display-name"));
        }
        auto displayName =
            cleanName(row.value(QStringLiteral("displayName")).toString());
        if (displayName.isEmpty())
        {
            displayName = cleanName(tagText(tags, "display-name"));
        }
        if (displayName.isEmpty())
        {
            displayName = login;
        }
        const auto channel = row.value(QStringLiteral("channel")).toString();
        auto text = row.value(QStringLiteral("text")).toString();
        text.replace(QLatin1Char('\r'), QLatin1Char(' '));
        text.replace(QLatin1Char('\n'), QLatin1Char(' '));

        if (first)
        {
            page.edge = sentAt.toString(Qt::ISODateWithMs) + QLatin1Char('|') +
                        text.left(80);
            first = false;
        }

        const bool clearChat =
            type == 2 || raw.contains(QStringLiteral(" CLEARCHAT "));
        const bool privmsg =
            !clearChat &&
            (type == 1 || raw.contains(QStringLiteral(" PRIVMSG ")));
        if (clearChat)
        {
            if (!sentAt.isValid() || login.isEmpty())
            {
                continue;
            }
            ModLine line;
            line.login = login.toLower();
            line.userId = tagText(tags, "target-user-id");
            if (line.userId.isEmpty())
            {
                line.userId = tagText(tags, "user-id");
            }
            line.channel = channel.trimmed().toLower();
            line.channelId = tagText(tags, "room-id");
            line.at = sentAt;
            bool durationOk = false;
            const auto duration =
                tagText(tags, "ban-duration").toInt(&durationOk);
            if (!durationOk || duration <= 0)
            {
                line.isBan = true;
            }
            else
            {
                line.durationSeconds = duration;
            }
            line.reason = tagText(tags, "ban-reason");
            line.reason.replace(QStringLiteral("\\s"), QStringLiteral(" "));
            page.moderation.push_back(std::move(line));
            continue;
        }

        if (!privmsg || text.isEmpty() || login.isEmpty() || !sentAt.isValid())
        {
            continue;
        }

        ChatLine line;
        line.login = login;
        line.displayName = displayName;
        line.userId = tagText(tags, "user-id");
        line.text = text;
        line.color = tagText(tags, "color");
        line.badges = tagText(tags, "badges");
        line.sentAt = sentAt;
        line.id = row.value(QStringLiteral("id")).toString();
        if (line.id.isEmpty())
        {
            line.id = tagText(tags, "id");
        }
        if (line.id.isEmpty())
        {
            line.id = fallbackId(channel, login, sentAt, text);
        }
        page.messages.push_back(std::move(line));
    }

    return page;
}

QStringList publicLogParseSelfCheck()
{
    QStringList failures;
    const auto fail = [&](const QString &message) {
        failures.push_back(message);
    };

    {
        const auto months = parseMonthList(
            R"({"availableLogs":[{"year":"2018","month":"1"},{"year":"2026","month":"6"},{"year":"2026","month":"12"},{"year":"2026","month":"12"}]})",
            nullptr);
        if (!months || months->size() != 3 ||
            months->at(0) != Month{2026, 12} ||
            months->at(1) != Month{2026, 6} || months->at(2) != Month{2018, 1})
        {
            fail(QStringLiteral("month list was not sorted newest first"));
        }
    }

    if (parseMonthList(QByteArray("{"), nullptr))
    {
        fail(QStringLiteral("invalid month JSON was accepted"));
    }

    {
        const auto page = parseMessagePage(
            R"({"messages":[{"text":"forsenAlright","displayName":"pajlada","timestamp":"2026-12-01T16:24:30.591Z","id":"233b4741-cf1f-4505-a982-8aba2c83d6db","tags":{"color":"#CC44FF","user-id":"11148817","badges":"moderator/1,subscriber/132"},"username":"pajlada","channel":"forsen","raw":"@id=233b4741 :pajlada!pajlada@pajlada.tmi.twitch.tv PRIVMSG #forsen :forsenAlright","type":1}]})",
            nullptr);
        if (!page || page->returned != 1 || page->messages.size() != 1 ||
            page->moderation.size() != 0)
        {
            fail(QStringLiteral("privmsg page shape"));
        }
        else
        {
            const auto &line = page->messages.at(0);
            if (line.text != QStringLiteral("forsenAlright") ||
                line.login != QStringLiteral("pajlada") ||
                line.userId != QStringLiteral("11148817") ||
                line.color != QStringLiteral("#CC44FF") ||
                line.id !=
                    QStringLiteral("233b4741-cf1f-4505-a982-8aba2c83d6db") ||
                !line.sentAt.isValid())
            {
                fail(QStringLiteral("privmsg fields"));
            }
        }
    }

    {
        const auto page = parseMessagePage(
            R"({"messages":[{"text":":forsen has been timed out for 60 seconds","displayName":":forsen","timestamp":"2022-06-27T13:11:49.048Z","id":"","tags":{"ban-duration":"60","room-id":"71092938","target-user-id":"22484632","user-id":"22484632"},"username":":forsen","channel":"xqc","raw":"@ban-duration=60 :tmi.twitch.tv CLEARCHAT #xqc ::forsen","type":2},{"text":"banned","displayName":"forsen","timestamp":"2022-06-27T13:12:00Z","id":"","tags":{"room-id":"71092938","target-user-id":"22484632"},"username":"forsen","channel":"xqc","raw":":tmi.twitch.tv CLEARCHAT #xqc :forsen","type":2}]})",
            nullptr);
        if (!page || page->returned != 2 || !page->messages.isEmpty() ||
            page->moderation.size() != 2)
        {
            fail(QStringLiteral("clearchat page shape"));
        }
        else
        {
            const auto &timeout = page->moderation.at(0);
            const auto &ban = page->moderation.at(1);
            if (timeout.isBan || timeout.durationSeconds != 60 ||
                timeout.login != QStringLiteral("forsen") ||
                timeout.userId != QStringLiteral("22484632") ||
                timeout.channel != QStringLiteral("xqc") ||
                timeout.channelId != QStringLiteral("71092938"))
            {
                fail(QStringLiteral("timeout clearchat fields"));
            }
            if (!ban.isBan || ban.durationSeconds != 0 ||
                ban.login != QStringLiteral("forsen"))
            {
                fail(QStringLiteral("ban clearchat fields"));
            }
        }
    }

    {
        QString error;
        const auto page = parseMessagePage(R"({"messages":[]})", &error);
        if (!page || page->returned != 0 || !error.isEmpty())
        {
            fail(QStringLiteral("empty page should succeed"));
        }
    }

    if (parseMessagePage(QByteArray("not-json"), nullptr))
    {
        fail(QStringLiteral("invalid message JSON was accepted"));
    }

    return failures;
}

}  // namespace chatterino::public_logs
