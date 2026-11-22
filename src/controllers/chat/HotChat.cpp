// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/chat/HotChat.hpp"

#include <QHash>

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>

namespace chatterino {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kRecentSeconds = 8;
constexpr int kBaselineSeconds = 60;
constexpr int kBucketCount = kRecentSeconds + kBaselineSeconds;

struct Series {
    std::array<int, kBucketCount> buckets{};
    Clock::time_point origin{};
    Clock::time_point started{};
    int index = 0;
    bool used = false;
};

std::mutex &hotMutex()
{
    static std::mutex mutex;
    return mutex;
}

QHash<QString, Series> &series()
{
    static QHash<QString, Series> values;
    return values;
}

QString keyFor(const QString &channelName)
{
    for (const auto ch : channelName)
    {
        if (ch.isSpace() || ch.isUpper())
        {
            return channelName.trimmed().toLower();
        }
    }
    return channelName;
}

void roll(Series &item, Clock::time_point now)
{
    if (!item.used)
    {
        item.used = true;
        item.origin = now;
        item.started = now;
        item.index = 0;
        return;
    }

    const auto steps =
        std::chrono::duration_cast<std::chrono::seconds>(now - item.origin)
            .count();
    if (steps <= 0)
    {
        return;
    }
    if (steps >= kBucketCount)
    {
        item.buckets.fill(0);
        item.index = 0;
        item.origin = now;
        return;
    }

    for (auto step = steps; step > 0; --step)
    {
        item.index = (item.index + 1) % kBucketCount;
        item.buckets[static_cast<size_t>(item.index)] = 0;
    }
    item.origin += std::chrono::seconds(steps);
}

int sumLast(const Series &item, int seconds)
{
    int total = 0;
    for (int age = 0; age < seconds; ++age)
    {
        auto index = item.index - age;
        if (index < 0)
        {
            index += kBucketCount;
        }
        total += item.buckets[static_cast<size_t>(index)];
    }
    return total;
}

void pruneIdle(Clock::time_point now)
{
    const auto cutoff = now - std::chrono::minutes(3);
    for (auto it = series().begin(); it != series().end();)
    {
        if (it->used && it->origin < cutoff)
        {
            it = series().erase(it);
        }
        else
        {
            ++it;
        }
    }
}

}  // namespace

HotChat &HotChat::instance()
{
    static HotChat value;
    return value;
}

void HotChat::note(const QString &channelName)
{
    const auto key = keyFor(channelName);
    if (key.isEmpty())
    {
        return;
    }

    std::lock_guard lock(hotMutex());
    auto &item = series()[key];
    const auto now = Clock::now();
    roll(item, now);
    item.buckets[static_cast<size_t>(item.index)] += 1;

    static int notes = 0;
    if (series().size() > 32 && ++notes % 64 == 0)
    {
        pruneIdle(now);
    }
}

bool HotChat::isHot(const QString &channelName, int sensitivity) const
{
    const auto key = keyFor(channelName);
    if (key.isEmpty())
    {
        return false;
    }
    sensitivity = std::clamp(sensitivity, 1, 10);
    const double t = (sensitivity - 1) / 9.0;
    const double multiplier = 6.0 - (t * 4.4);
    const double minRate = 12.0 - (t * 10.0);

    std::lock_guard lock(hotMutex());
    const auto it = series().find(key);
    if (it == series().end())
    {
        return false;
    }

    const auto now = Clock::now();
    roll(*it, now);
    const auto recentCount = sumLast(*it, kRecentSeconds);
    const auto baselineCount =
        sumLast(*it, kBucketCount) - recentCount;
    const double recentRate = recentCount / 8.0;
    const double baselineRate = baselineCount / 60.0;
    const auto observedFor = now - it->started;
    if (observedFor < std::chrono::seconds(20))
    {
        return recentRate >= minRate * 1.5;
    }
    return recentRate >= minRate && recentRate >= baselineRate * multiplier;
}

}  // namespace chatterino
