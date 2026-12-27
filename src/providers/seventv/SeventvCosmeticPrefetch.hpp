// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QString>

namespace chatterino {

/// Gets 7TV paints and badges onto chatters as early as possible.
///
/// The 7TV event API only announces a user's cosmetics when their own client
/// reports presence in a channel we're subscribed to, which can be minutes
/// after we first see them chat. This fills the gap in two ways:
///
///  - A disk cache of everyone's last known paint and badge, applied the
///    moment a chatter's message is built, so returning chatters show their
///    cosmetics on their very first message after startup.
///  - Batched lookups (50 users per 7TV request) for chatters we don't know
///    yet or haven't checked recently.
///
/// Live event API updates always win over anything this applies.
class SeventvCosmeticPrefetch
{
public:
    static SeventvCosmeticPrefetch &instance();

    /// Load the cache and warm the most common paints and badges. GUI thread.
    void start();

    /// Write the cache to disk in the background. GUI thread.
    void save();

    /// Write the cache to disk before returning, for shutdown. GUI thread.
    void saveNow();

    /// A Twitch chatter's message is being built. Safe from any thread.
    void noteChatter(const QString &userID, const QString &login);

private:
    SeventvCosmeticPrefetch() = default;
    void saveImpl(bool blocking);
};

}  // namespace chatterino
