// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/FollowedChannelsWindow.hpp"

#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/Command.hpp"
#include "controllers/commands/CommandController.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/twitch/LiveController.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/Helix.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitContainer.hpp"
#include "widgets/Window.hpp"

#include <QCheckBox>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QTableView>

using namespace chatterino;
using ::testing::NiceMock;

namespace {

class EmptyLiveController : public ITwitchLiveController
{
public:
    void add(const std::shared_ptr<TwitchChannel> & /*newChannel*/) override
    {
    }
};

class ChannelCreatingServer : public mock::MockTwitchIrcServer
{
public:
    ChannelPtr getOrAddChannel(const QString &name) override
    {
        auto &channel = this->channels[name];
        if (!channel)
        {
            channel = std::make_shared<Channel>(name, Channel::Type::Twitch);
        }
        return channel;
    }

    std::map<QString, ChannelPtr> channels;
};

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args, this->paths_, this->settings, this->theme,
                        this->fonts)
        , commands(this->paths_)
    {
    }

    HotkeyController *getHotkeys() override
    {
        return &this->hotkeys;
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    CommandController *getCommands() override
    {
        return &this->commands;
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    ITwitchLiveController *getTwitchLiveController() override
    {
        return &this->liveController;
    }

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

    mock::EmptyLogging logging;
    HotkeyController hotkeys;
    AccountController accounts;
    WindowManager windowManager;
    CommandController commands;
    mock::EmoteController emotes;
    ChannelCreatingServer twitch;
    EmptyLiveController liveController;
};

HelixStream makeStream(const QString &id, const QString &name, int viewers)
{
    return HelixStream(QJsonObject{
        {"user_id", id},
        {"user_login", name.toLower()},
        {"user_name", name},
        {"game_name", "Just Chatting"},
        {"title", name + " is live"},
        {"viewer_count", viewers},
        {"started_at",
         QDateTime::currentDateTimeUtc().addSecs(-3720).toString(Qt::ISODate)},
    });
}

HelixFollowedChannel makeFollow(const QString &id, const QString &name)
{
    return HelixFollowedChannel(QJsonObject{
        {"broadcaster_id", id},
        {"broadcaster_login", name.toLower()},
        {"broadcaster_name", name},
        {"followed_at", "2024-07-28T19:44:47Z"},
    });
}

}  // namespace

TEST(FollowedChannelsWindow, ListsAndOpensLiveChannels)
{
    MockApplication app;
    NiceMock<mock::Helix> helix;
    initializeHelix(&helix);

    app.accounts.twitch.accounts.append(
        std::make_shared<TwitchAccount>("me", "token", "client", "1"));
    app.accounts.twitch.currentUsername = "me";
    app.accounts.twitch.load();
    ASSERT_FALSE(app.accounts.twitch.getCurrent()->isAnon());

    ON_CALL(helix, getFollowedStreams)
        .WillByDefault([](auto, const auto &page, const auto &, auto &&) {
            // two pages, the list only shows up once both have arrived
            page({makeStream("10", "Small", 25)}, {.done = false});
            page({makeStream("11", "Big", 90'000)}, {.done = true});
        });
    ON_CALL(helix, getFollowedChannels)
        .WillByDefault([](auto, const auto &page, const auto &, auto &&) {
            page({makeFollow("10", "Small"), makeFollow("11", "Big"),
                  makeFollow("12", "Sleeping")},
                 {.done = true});
        });

    Window window(WindowType::Popup, nullptr);
    FollowedChannelsWindow popup(&window);
    popup.setAttribute(Qt::WA_DeleteOnClose, false);

    auto *list = popup.findChild<QTableView *>();
    auto *showOffline = popup.findChild<QCheckBox *>();
    auto *search = popup.findChild<QLineEdit *>();
    ASSERT_NE(list, nullptr);
    ASSERT_NE(showOffline, nullptr);
    ASSERT_NE(search, nullptr);

    auto *model = list->model();
    auto text = [&](int row, int column) {
        return model->index(row, column).data().toString();
    };

    // Only live channels, the one with the most viewers first
    ASSERT_EQ(model->rowCount(), 2);
    EXPECT_EQ(text(0, 0), "Big");
    EXPECT_EQ(text(0, 1), "90,000");
    EXPECT_EQ(text(0, 2), "1h 2m");
    EXPECT_EQ(text(0, 3), "Just Chatting");
    EXPECT_EQ(text(0, 4), "Big is live");
    EXPECT_EQ(text(1, 0), "Small");

    const auto shot = qEnvironmentVariable("CHATTERINO_TEST_SCREENSHOT_DIR");
    if (!shot.isEmpty())
    {
        popup.show();
        QCoreApplication::processEvents();
        popup.grab().save(shot + "/followed.png");
    }

    showOffline->setChecked(true);
    EXPECT_EQ(model->rowCount(), 3);
    search->setText("sleep");
    ASSERT_EQ(model->rowCount(), 1);
    EXPECT_EQ(text(0, 0), "Sleeping");
    search->clear();
    showOffline->setChecked(false);

    // Opening a channel adds a tab, opening it again goes back to that tab
    auto &notebook = window.getNotebook();
    const auto before = notebook.getPageCount();
    Q_EMIT list->activated(model->index(0, 0));
    ASSERT_EQ(notebook.getPageCount(), before + 1);
    auto *opened = notebook.getSelectedPage();

    Q_EMIT list->activated(model->index(1, 0));
    ASSERT_EQ(notebook.getPageCount(), before + 2);
    EXPECT_NE(notebook.getSelectedPage(), opened);

    Q_EMIT list->activated(model->index(0, 0));
    EXPECT_EQ(notebook.getPageCount(), before + 2);
    EXPECT_EQ(notebook.getSelectedPage(), opened);
}
