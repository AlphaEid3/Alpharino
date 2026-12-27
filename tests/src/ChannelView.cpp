// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/helper/ChannelView.hpp"

#include "common/Channel.hpp"
#include "messages/MessageBuilder.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "widgets/buttons/LabelButton.hpp"
#include "widgets/Scrollbar.hpp"

#include <QCoreApplication>
#include <QEventLoop>
#include <QLabel>
#include <QTimer>

#include <algorithm>

using namespace chatterino;

namespace {

class MockApplication : public mock::BaseApplication
{
public:
    MockApplication()
        : windowManager(this->args, this->paths_, this->settings, this->theme,
                        this->fonts)
    {
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    mock::MockTwitchIrcServer twitch;
    WindowManager windowManager;
};

}  // namespace

TEST(ChannelViewTest, GoToBottomGeometryUpdatesWhenScaleChanges)
{
    MockApplication mockApplication;

    ChannelView view(nullptr);
    view.resize(320, 180);

    const auto widgets = view.findChildren<QWidget *>();
    const auto it =
        std::find_if(widgets.begin(), widgets.end(), [](QWidget *w) {
            return dynamic_cast<LabelButton *>(w) != nullptr;
        });
    auto *button =
        it == widgets.end() ? nullptr : dynamic_cast<LabelButton *>(*it);
    ASSERT_NE(button, nullptr);

    auto *scrollbar = view.scrollbar();
    ASSERT_NE(scrollbar, nullptr);

    auto *label = button->findChild<QLabel *>();
    ASSERT_NE(label, nullptr);

    const auto initialHeight = button->height();
    const auto initialScrollbarWidth = scrollbar->width();
    const auto initialLabelFontHeight = label->fontMetrics().height();

    view.setOverrideScale(1.5F);
    // the label picks up the button's font on the next event loop pass
    QCoreApplication::processEvents();

    EXPECT_GT(button->height(), initialHeight);
    EXPECT_GT(scrollbar->width(), initialScrollbarWidth);
    EXPECT_GT(label->fontMetrics().height(), initialLabelFontHeight);
    EXPECT_EQ(label->font(), button->font());
    EXPECT_EQ(button->height(), int(view.scale() * 26));
    EXPECT_EQ(button->geometry().bottom(), view.rect().bottom());
    EXPECT_EQ(scrollbar->width(), int(view.scale() * 16));
}

TEST(ChannelViewTest, TwitchBurstLaysOutOnceAndKeepsFollowingBottom)
{
    MockApplication mockApplication;
    mockApplication.settings.enableSmoothScrollingNewMessages = false;

    auto channel = std::make_shared<Channel>("burst", Channel::Type::Twitch);
    ChannelView view(nullptr);
    view.resize(320, 180);
    view.setChannel(channel);
    view.show();
    QCoreApplication::processEvents();

    for (int i = 0; i < 30; ++i)
    {
        channel->addMessage(makeSystemMessage(QString("warm-up %1").arg(i)),
                            MessageContext::Repost);
    }
    QCoreApplication::processEvents();
    auto *scrollbar = view.scrollbar();
    ASSERT_TRUE(scrollbar->isAtBottom());

    mockApplication.settings.enableSmoothScrolling = true;
    mockApplication.settings.enableSmoothScrollingNewMessages = true;

    const auto initialSize = view.getMessagesSnapshot().size();
    int updates = 0;
    auto connection = scrollbar->getDesiredValueChanged().connect([&updates] {
        ++updates;
    });
    for (int i = 0; i < 100; ++i)
    {
        channel->addMessage(makeSystemMessage(QString("burst %1").arg(i)),
                            MessageContext::Repost);
    }
    EXPECT_EQ(channel->countMessages(), 130);
    EXPECT_EQ(updates, 0);
    QCoreApplication::processEvents();
    EXPECT_EQ(updates, 1);
    EXPECT_TRUE(scrollbar->isAtBottom());
    EXPECT_EQ(view.getMessagesSnapshot().size(), initialSize + 100);

    // Smooth scrolling normally settles in well under a second, but a busy
    // machine can need longer
    for (int i = 0; i < 100 && scrollbar->getCurrentValue() !=
                                   scrollbar->getDesiredValue();
         ++i)
    {
        QEventLoop animation;
        QTimer::singleShot(50, &animation, &QEventLoop::quit);
        animation.exec();
    }
    EXPECT_DOUBLE_EQ(scrollbar->getCurrentValue(),
                     scrollbar->getDesiredValue());
    connection.disconnect();
}
