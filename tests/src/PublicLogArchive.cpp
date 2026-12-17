// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/PublicLogParse.hpp"
#include "Test.hpp"

using namespace chatterino;

TEST(PublicLogArchive, ParseSelfCheck)
{
    const auto errors = public_logs::publicLogParseSelfCheck();
    ASSERT_TRUE(errors.isEmpty()) << errors.join('\n').toStdString();
}
