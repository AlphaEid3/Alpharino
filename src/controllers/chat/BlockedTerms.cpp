// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/chat/BlockedTerms.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "providers/twitch/api/TwitchGql.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"

#include <QDateTime>
#include <QHash>
#include <QRegularExpression>
#include <QStringList>

#include <mutex>
#include <vector>

using namespace Qt::Literals::StringLiterals;

namespace chatterino {
namespace {

struct CachedPhrase {
    QString original;
    QString lowered;
};

struct CacheEntry {
    std::vector<CachedPhrase> phrases;
    QDateTime fetchedAt;
    bool inFlight = false;
};

std::mutex &cacheMutex()
{
    static std::mutex mutex;
    return mutex;
}

QHash<QString, CacheEntry> &cache()
{
    static QHash<QString, CacheEntry> entries;
    return entries;
}

struct LocalPhrase {
    QString original;
    QString lowered;
};

struct LocalPhraseCache {
    QString raw;
    std::vector<LocalPhrase> phrases;
};

LocalPhraseCache &localPhraseCache()
{
    static LocalPhraseCache cache;
    return cache;
}

const std::vector<LocalPhrase> &localPhrases()
{
    auto &cache = localPhraseCache();
    const auto raw = getSettings()->localBlockedTerms.getValue();
    if (cache.raw == raw)
    {
        return cache.phrases;
    }

    cache.raw = raw;
    cache.phrases.clear();
    static const QRegularExpression separator(u"[,\\n]"_s);
    for (const auto &part : raw.split(separator, Qt::SkipEmptyParts))
    {
        const auto phrase = part.trimmed();
        if (phrase.isEmpty())
        {
            continue;
        }
        cache.phrases.push_back({phrase, phrase.toLower()});
    }
    return cache.phrases;
}

QString matchLowered(const QString &haystack,
                     const std::vector<LocalPhrase> &phrases)
{
    if (phrases.empty() || haystack.isEmpty())
    {
        return {};
    }
    const auto lower = haystack.toLower();
    for (const auto &phrase : phrases)
    {
        if (lower.contains(phrase.lowered))
        {
            return phrase.original;
        }
    }
    return {};
}

QString matchIn(const QString &haystack, const QStringList &phrases)
{
    if (phrases.isEmpty() || haystack.isEmpty())
    {
        return {};
    }
    const auto lower = haystack.toLower();
    for (const auto &phrase : phrases)
    {
        const auto lowered = phrase.toLower();
        if (lower.contains(lowered))
        {
            return phrase;
        }
    }
    return {};
}

}  // namespace

void prepareChannelBlockedTerms(TwitchChannel *channel)
{
    if (channel == nullptr || (!channel->isMod() && !channel->isBroadcaster()))
    {
        return;
    }

    const auto channelId = channel->roomId();
    if (channelId.isEmpty())
    {
        return;
    }

    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return;
    }
    const auto user = app->getAccounts()->twitch.getCurrent();
    if (user->isAnon())
    {
        return;
    }

    {
        std::lock_guard lock(cacheMutex());
        auto &entry = cache()[channelId];
        if (entry.inFlight)
        {
            return;
        }
        if (entry.fetchedAt.isValid() &&
            entry.fetchedAt.secsTo(QDateTime::currentDateTimeUtc()) < 120)
        {
            return;
        }
        entry.inFlight = true;
    }

    const auto token = user->getOAuthToken();
    TwitchGql::getChannelBlockedTerms(
        channelId, token,
        [channelId](QVector<GqlBlockedTerm> terms) {
            const auto now = QDateTime::currentDateTimeUtc();
            std::vector<CachedPhrase> phrases;
            phrases.reserve(static_cast<size_t>(terms.size()));
            for (const auto &term : terms)
            {
                const auto phrase = term.phrase.trimmed();
                if (phrase.isEmpty())
                {
                    continue;
                }
                if (!term.expiresAt.isEmpty())
                {
                    auto expires = QDateTime::fromString(term.expiresAt,
                                                         Qt::ISODateWithMs);
                    if (!expires.isValid())
                    {
                        expires =
                            QDateTime::fromString(term.expiresAt, Qt::ISODate);
                    }
                    if (expires.isValid() && expires.toUTC() <= now)
                    {
                        continue;
                    }
                }
                phrases.push_back({phrase, phrase.toLower()});
            }

            std::lock_guard lock(cacheMutex());
            auto &entry = cache()[channelId];
            entry.phrases = std::move(phrases);
            entry.fetchedAt = now;
            entry.inFlight = false;
        },
        [channelId](const QString &) {
            std::lock_guard lock(cacheMutex());
            auto &entry = cache()[channelId];
            entry.inFlight = false;
            if (!entry.fetchedAt.isValid())
            {
                entry.fetchedAt = QDateTime::currentDateTimeUtc();
            }
        });
}

QString matchingBlockedTerm(const QString &message, const Channel *channel)
{
    if (auto local = matchLowered(message, localPhrases()); !local.isEmpty())
    {
        return local;
    }

    const auto *twitch = dynamic_cast<const TwitchChannel *>(channel);
    if (twitch == nullptr || (!twitch->isMod() && !twitch->isBroadcaster()))
    {
        return {};
    }

    const auto channelId = twitch->roomId();
    if (channelId.isEmpty())
    {
        return {};
    }

    std::vector<LocalPhrase> phrases;
    {
        std::lock_guard lock(cacheMutex());
        const auto &cached = cache().value(channelId).phrases;
        phrases.reserve(cached.size());
        for (const auto &phrase : cached)
        {
            phrases.push_back({phrase.original, phrase.lowered});
        }
    }
    return matchLowered(message, phrases);
}

}  // namespace chatterino
