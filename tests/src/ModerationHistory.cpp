// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/ModerationHistory.hpp"

#include "Test.hpp"

using namespace chatterino;

TEST(ModerationHistory, SelfCheck)
{
    const auto errors = moderation_history::moderationHistorySelfCheck();
    ASSERT_TRUE(errors.isEmpty()) << errors.join('\n').toStdString();
}
