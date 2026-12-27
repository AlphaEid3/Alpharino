// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/seventv/SeventvCosmeticPrefetch.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvBadges.hpp"
#include "providers/seventv/SeventvPaints.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "util/PostToThread.hpp"

#include <QDateTime>
#include <QFile>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QSaveFile>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace chatterino {
namespace {

// 7TV rejects a query with 100 aliased lookups as too complex; 50 is fine.
constexpr int kBatchSize = 50;
constexpr int kMaxInFlight = 3;
// How long a remembered paint or badge is trusted before it's checked again
// in the background. Short on purpose: the remembered value only exists to
// show something instantly, and the check corrects it within a second if the
// user changed or removed it.
constexpr qint64 kRefreshAfterMs = 10LL * 60 * 1000;
// Users with no 7TV account or no cosmetics, checked again after this.
constexpr qint64 kEmptyRefreshAfterMs = 6LL * 60 * 60 * 1000;
// Entries not seen for this long are dropped from the disk cache.
constexpr qint64 kForgetAfterMs = 21LL * 24 * 60 * 60 * 1000;
constexpr int kMaxEntries = 60000;
// How many of the most common cached paints and badges to fetch on startup.
constexpr int kWarmCount = 150;

const QUrl GQL_V4(QStringLiteral("https://7tv.io/v4/gql"));

struct Entry {
    QString login;
    QString paintID;
    QString badgeID;
    qint64 checkedMs = 0;
    qint64 seenMs = 0;
};

struct Pending {
    QString userID;
    QString login;
};

struct State {
    std::mutex mutex;
    QHash<QString, Entry> cache;
    // Users handled already this session, so the hot path is one lookup.
    QSet<QString> seenThisSession;
    // What we applied from the cache, so a fresher lookup may replace it.
    QHash<QString, QString> paintFromCache;
    QHash<QString, QString> badgeFromCache;
    std::deque<Pending> queue;
    QSet<QString> queued;
    int inFlight = 0;
    bool flushScheduled = false;
    bool dirty = false;
    bool started = false;
};

State &state()
{
    static State value;
    return value;
}

QObject &guard()
{
    static QObject object;
    return object;
}

QString cachePath()
{
    return getApp()->getPaths().miscDirectory +
           QStringLiteral("/seventv-cosmetics.json");
}

bool cosmeticsWanted()
{
    const auto *settings = getSettings();
    return settings->displaySevenTVPaints || settings->showBadgesSevenTV;
}

seventv::eventapi::User makeUser(const QString &userID, const QString &login)
{
    return seventv::eventapi::TwitchUser(QJsonObject{
        {QStringLiteral("id"), userID},
        {QStringLiteral("username"), login},
    });
}

// Show cached cosmetics right away, unless something live already did.
void applyCached(State &st, const QString &userID, const Entry &entry)
{
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return;
    }
    if (!entry.paintID.isEmpty() &&
        !app->getSeventvPaints()->getPaint(entry.login, false))
    {
        const auto user = makeUser(userID, entry.login);
        st.paintFromCache.insert(userID, entry.paintID);
        app->getSeventvPaints()->assignPaintToUsers(entry.paintID,
                                                    std::span(&user, 1));
    }
    if (!entry.badgeID.isEmpty() &&
        !app->getSeventvBadges()->getBadge({userID}))
    {
        st.badgeFromCache.insert(userID, entry.badgeID);
        app->getSeventvBadges()->assignBadgeToUser(entry.badgeID, {userID});
        app->getSeventvBadges()->loadBadgeByID(entry.badgeID);
    }
}

void scheduleFlush(State &st);

void flush();

struct Lookup {
    Pending user;
    std::uint64_t paintLookup = 0;
    std::uint64_t badgeLookup = 0;
};

void applyResult(const Lookup &lookup, const QString &paintID,
                 const QString &badgeID)
{
    auto *app = tryGetApp();
    if (app == nullptr || isAppAboutToQuit())
    {
        return;
    }
    auto &st = state();
    const auto &userID = lookup.user.userID;
    const auto &login = lookup.user.login;
    std::optional<QString> stalePaint;
    std::optional<QString> staleBadge;
    {
        std::lock_guard lock(st.mutex);
        auto &entry = st.cache[userID];
        entry.login = login;
        entry.paintID = paintID;
        entry.badgeID = badgeID;
        entry.checkedMs = QDateTime::currentMSecsSinceEpoch();
        entry.seenMs = entry.checkedMs;
        st.dirty = true;
        if (auto it = st.paintFromCache.find(userID);
            it != st.paintFromCache.end())
        {
            stalePaint = it.value();
            st.paintFromCache.erase(it);
        }
        if (auto it = st.badgeFromCache.find(userID);
            it != st.badgeFromCache.end())
        {
            staleBadge = it.value();
            st.badgeFromCache.erase(it);
        }
    }

    const auto user = makeUser(userID, login);
    auto *paints = app->getSeventvPaints();
    auto *badges = app->getSeventvBadges();

    // Paint. A value we applied from the cache may be replaced freely, as
    // long as nothing live has changed it since.
    const auto current = paints->getPaint(login, false);
    const bool cacheStillShowing =
        stalePaint && current && current->id == *stalePaint;
    if (cacheStillShowing && *stalePaint != paintID)
    {
        if (paintID.isEmpty())
        {
            paints->clearPaintFromUsers(*stalePaint, std::span(&user, 1));
        }
        else
        {
            paints->assignPaintToUsers(paintID, std::span(&user, 1));
        }
    }
    else if (!paintID.isEmpty() && lookup.paintLookup != 0)
    {
        paints->assignPaintToUsers(paintID, std::span(&user, 1),
                                   lookup.paintLookup);
    }

    // Badge, same rules.
    const auto currentBadge = badges->getBadge({userID});
    const bool badgeCacheShowing =
        staleBadge && currentBadge && (*currentBadge)->id.string == *staleBadge;
    if (badgeCacheShowing && *staleBadge != badgeID)
    {
        if (badgeID.isEmpty())
        {
            badges->clearBadgeFromUser(*staleBadge, {userID});
        }
        else
        {
            badges->assignBadgeToUser(badgeID, {userID});
            badges->loadBadgeByID(badgeID);
        }
    }
    else if (!badgeID.isEmpty() && lookup.badgeLookup != 0)
    {
        badges->assignBadgeToUser(badgeID, {userID}, lookup.badgeLookup);
        badges->loadBadgeByID(badgeID);
    }
}

void requestBatch(std::vector<Lookup> batch)
{
    QString query = QStringLiteral("query { users {");
    for (size_t i = 0; i < batch.size(); ++i)
    {
        query += QStringLiteral(" u%1: userByConnection(platform: TWITCH, "
                                "platformId: \"%2\") { style { activePaintId "
                                "activeBadgeId } }")
                     .arg(i)
                     .arg(batch[i].user.userID);
    }
    query += QStringLiteral(" } }");

    NetworkRequest(GQL_V4, NetworkRequestType::Post)
        .caller(&guard())
        .timeout(15000)
        .maximumResponseSize(1024 * 1024)
        .json(QJsonObject{{QStringLiteral("query"), query}})
        .onSuccess([batch](const NetworkResult &result) {
            const auto root = result.parseJson();
            const auto users = root[u"data"][u"users"].toObject();
            if (users.isEmpty())
            {
                return;
            }
            for (size_t i = 0; i < batch.size(); ++i)
            {
                const auto user =
                    users.value(QStringLiteral("u%1").arg(i)).toObject();
                const auto style = user[u"style"].toObject();
                applyResult(batch[i],
                            style[u"activePaintId"].toString().toUpper(),
                            style[u"activeBadgeId"].toString().toUpper());
            }
        })
        .finally([] {
            auto &st = state();
            {
                std::lock_guard lock(st.mutex);
                st.inFlight = std::max(0, st.inFlight - 1);
                if (st.queue.empty())
                {
                    return;
                }
            }
            flush();
        })
        .execute();
}

// GUI thread.
void flush()
{
    auto *app = tryGetApp();
    if (app == nullptr || isAppAboutToQuit())
    {
        return;
    }
    auto &st = state();
    for (;;)
    {
        std::vector<Pending> users;
        {
            std::lock_guard lock(st.mutex);
            st.flushScheduled = false;
            if (st.inFlight >= kMaxInFlight || st.queue.empty())
            {
                return;
            }
            // Newest first: whoever is chatting right now matters most.
            while (!st.queue.empty() &&
                   static_cast<int>(users.size()) < kBatchSize)
            {
                users.push_back(std::move(st.queue.back()));
                st.queue.pop_back();
                st.queued.remove(users.back().userID);
            }
            st.inFlight++;
        }

        std::vector<Lookup> batch;
        batch.reserve(users.size());
        for (auto &user : users)
        {
            Lookup lookup;
            lookup.paintLookup =
                app->getSeventvPaints()->beginTwitchAssignmentLookup(
                    user.login);
            lookup.badgeLookup =
                app->getSeventvBadges()->beginAssignmentLookup({user.userID});
            lookup.user = std::move(user);
            batch.push_back(std::move(lookup));
        }
        requestBatch(std::move(batch));
    }
}

void scheduleFlush(State &st)
{
    // Called with the mutex held.
    if (st.flushScheduled)
    {
        return;
    }
    st.flushScheduled = true;
    // A short delay lets a burst of new chatters share one request.
    postToThread([] {
        QTimer::singleShot(80, &guard(), [] {
            flush();
        });
    });
}

Entry entryFromJson(const QJsonObject &obj)
{
    return Entry{
        .login = obj[u"l"].toString(),
        .paintID = obj[u"p"].toString(),
        .badgeID = obj[u"b"].toString(),
        .checkedMs = static_cast<qint64>(obj[u"c"].toDouble()),
        .seenMs = static_cast<qint64>(obj[u"s"].toDouble()),
    };
}

}  // namespace

SeventvCosmeticPrefetch &SeventvCosmeticPrefetch::instance()
{
    static SeventvCosmeticPrefetch value;
    return value;
}

void SeventvCosmeticPrefetch::start()
{
    auto &st = state();
    QHash<QString, int> paintUse;
    QHash<QString, int> badgeUse;
    {
        std::lock_guard lock(st.mutex);
        if (st.started)
        {
            return;
        }
        st.started = true;

        QFile file(cachePath());
        if (file.open(QIODevice::ReadOnly))
        {
            const auto root = QJsonDocument::fromJson(file.readAll()).object();
            const auto users = root[u"users"].toObject();
            const auto now = QDateTime::currentMSecsSinceEpoch();
            st.cache.reserve(static_cast<int>(users.size()));
            for (auto it = users.begin(); it != users.end(); ++it)
            {
                auto entry = entryFromJson(it.value().toObject());
                if (entry.login.isEmpty() ||
                    now - entry.seenMs > kForgetAfterMs)
                {
                    continue;
                }
                if (!entry.paintID.isEmpty())
                {
                    paintUse[entry.paintID]++;
                }
                if (!entry.badgeID.isEmpty())
                {
                    badgeUse[entry.badgeID]++;
                }
                st.cache.insert(it.key(), std::move(entry));
            }
        }
    }

    // Fetch the definitions of the most common cosmetics up front, so the
    // first messages after startup can show them without waiting.
    auto top = [](const QHash<QString, int> &use) {
        std::vector<std::pair<int, QString>> ranked;
        ranked.reserve(use.size());
        for (auto it = use.begin(); it != use.end(); ++it)
        {
            ranked.emplace_back(it.value(), it.key());
        }
        std::ranges::sort(ranked, std::greater{});
        QStringList ids;
        for (const auto &[count, id] : ranked)
        {
            if (ids.size() >= kWarmCount)
            {
                break;
            }
            ids.push_back(id);
        }
        return ids;
    };
    if (getSettings()->displaySevenTVPaints)
    {
        const auto paintIDs = top(paintUse);
        if (!paintIDs.isEmpty())
        {
            getApp()->getSeventvPaints()->loadPaintsByID(paintIDs);
        }
    }

    // Badge definitions only load for assigned badges, so warm them by id
    // through the same batched path the badge registry uses.
    if (getSettings()->showBadgesSevenTV)
    {
        for (const auto &id : top(badgeUse))
        {
            getApp()->getSeventvBadges()->loadBadgeByID(id);
        }
    }

    // Save now and then, so a crash doesn't lose a long session's lookups.
    auto *timer = new QTimer(&guard());
    timer->setInterval(std::chrono::minutes(5));
    QObject::connect(timer, &QTimer::timeout, &guard(), [this] {
        this->save();
    });
    timer->start();
}

namespace {

// Builds and writes the cache file. Runs off the GUI thread for the periodic
// save, since a large cache takes a noticeable time to serialize.
void writeCache(QHash<QString, Entry> cache, const QString &path)
{
    std::vector<std::pair<qint64, QString>> order;
    order.reserve(cache.size());
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = cache.cbegin(); it != cache.cend(); ++it)
    {
        if (now - it->seenMs <= kForgetAfterMs)
        {
            order.emplace_back(it->seenMs, it.key());
        }
    }
    // Keep the most recently seen users if the cache grew too big.
    std::ranges::sort(order, std::greater{});
    if (order.size() > kMaxEntries)
    {
        order.resize(kMaxEntries);
    }

    QJsonObject users;
    for (const auto &[seen, id] : order)
    {
        const auto &entry = *cache.constFind(id);
        QJsonObject obj{
            {QStringLiteral("l"), entry.login},
            {QStringLiteral("c"), static_cast<double>(entry.checkedMs)},
            {QStringLiteral("s"), static_cast<double>(entry.seenMs)},
        };
        if (!entry.paintID.isEmpty())
        {
            obj.insert(QStringLiteral("p"), entry.paintID);
        }
        if (!entry.badgeID.isEmpty())
        {
            obj.insert(QStringLiteral("b"), entry.badgeID);
        }
        users.insert(id, obj);
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
    {
        return;
    }
    file.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), 1},
                                         {QStringLiteral("users"), users}})
                   .toJson(QJsonDocument::Compact));
    file.commit();
}

std::mutex &writeMutex()
{
    static std::mutex value;
    return value;
}

}  // namespace

void SeventvCosmeticPrefetch::save()
{
    this->saveImpl(false);
}

void SeventvCosmeticPrefetch::saveNow()
{
    this->saveImpl(true);
}

void SeventvCosmeticPrefetch::saveImpl(bool blocking)
{
    auto &st = state();
    QHash<QString, Entry> snapshot;
    {
        std::lock_guard lock(st.mutex);
        if (!st.started || !st.dirty)
        {
            return;
        }
        st.dirty = false;
        // Implicitly shared: this copy is free, the cache detaches on the
        // next write.
        snapshot = st.cache;
    }
    auto job = [snapshot = std::move(snapshot), path = cachePath()]() mutable {
        std::lock_guard lock(writeMutex());
        writeCache(std::move(snapshot), path);
    };
    if (blocking)
    {
        job();
    }
    else
    {
        std::thread(std::move(job)).detach();
    }
}

void SeventvCosmeticPrefetch::noteChatter(const QString &userID,
                                          const QString &login)
{
    if (userID.isEmpty() || login.isEmpty() || !cosmeticsWanted())
    {
        return;
    }
    auto &st = state();
    std::lock_guard lock(st.mutex);
    if (!st.started || st.seenThisSession.contains(userID))
    {
        return;
    }
    st.seenThisSession.insert(userID);

    const auto now = QDateTime::currentMSecsSinceEpoch();
    const auto lower = login.toLower();
    auto it = st.cache.find(userID);
    bool needLookup = true;
    if (it != st.cache.end())
    {
        it->seenMs = now;
        st.dirty = true;
        if (it->login == lower)
        {
            applyCached(st, userID, *it);
            const bool empty = it->paintID.isEmpty() && it->badgeID.isEmpty();
            const auto age = now - it->checkedMs;
            needLookup = age > (empty ? kEmptyRefreshAfterMs : kRefreshAfterMs);
        }
        else
        {
            // Renamed: the paint is keyed by login, so look it up again.
            it->login = lower;
        }
    }
    if (needLookup && !st.queued.contains(userID))
    {
        st.queued.insert(userID);
        st.queue.push_back({userID, lower});
        scheduleFlush(st);
    }
}

}  // namespace chatterino
