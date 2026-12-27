// SPDX-FileCopyrightText: 2016 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "widgets/BaseWindow.hpp"

#include <pajlada/settings/setting.hpp>
#include <pajlada/signals/signal.hpp>
#include <pajlada/signals/signalholder.hpp>

class QLabel;
class QLayout;
class QPushButton;

namespace chatterino {

class PixmapButton;
class LabelButton;
class Theme;
class UpdateDialog;
class SplitNotebook;
class Channel;

/**
 * @exposeenum c2.WindowType
 */
enum class WindowType { Main, Popup, Attached };

class Window : public BaseWindow
{
    Q_OBJECT

public:
    explicit Window(WindowType type, QWidget *parent);

    WindowType getType();
    SplitNotebook &getNotebook();
    void showFollowedChannels();

    pajlada::Signals::NoArgSignal closed;

protected:
    void closeEvent(QCloseEvent *event) override;
    bool event(QEvent *event) override;
    void themeChangedEvent() override;

private:
    void addCustomTitlebarButtons();
    void addDebugStuff(
        std::map<QString, std::function<QString(std::vector<QString>)>>
            &actions);
    void addShortcuts() override;
    void addLayout();
    void onAccountSelected();
    void addMenuBar();
    void addUpdateNotice(QLayout *layout);
    void refreshUpdateNotice();

    WindowType type_;

    SplitNotebook *notebook_;
    LabelButton *userLabel_ = nullptr;
    std::shared_ptr<UpdateDialog> updateDialogHandle_;

    pajlada::Signals::SignalHolder signalHolder_;

    PixmapButton *streamerModeTitlebarIcon_ = nullptr;
    QWidget *updateNotice_ = nullptr;
    QLabel *updateNoticeLabel_ = nullptr;
    QPushButton *updateNowButton_ = nullptr;
    QLabel *updateNotesLabel_ = nullptr;
    void updateStreamerModeIcon();

    friend class Notebook;
};

}  // namespace chatterino
