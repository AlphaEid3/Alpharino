// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/commands/builtin/Baseline.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/CommandContext.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "widgets/dialogs/BaselineBansPopup.hpp"

namespace chatterino::commands {

QString baseline(const CommandContext &ctx)
{
    if (ctx.channel == nullptr)
    {
        qCWarning(chatterinoCommands)
            << "The /baseline command requires a channel.";
        return {};
    }

    const auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (account->isAnon() ||
        account->getUserName().compare(QStringLiteral("3eld"),
                                       Qt::CaseInsensitive) != 0)
    {
        ctx.channel->addSystemMessage(
            QStringLiteral("/baseline is not available for this account."));
        return {};
    }

    BaselineBansPopup::showPopup();
    return {};
}

}  // namespace chatterino::commands
