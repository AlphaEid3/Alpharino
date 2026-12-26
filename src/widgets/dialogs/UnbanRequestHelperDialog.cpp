// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/UnbanRequestHelperDialog.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "messages/Link.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/baseline/BaselineClient.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/api/TwitchGql.hpp"
#include "providers/twitch/PublicLogArchive.hpp"
#include "providers/twitch/TwitchAccountManager.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/twitch/UnbanRequestClient.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "util/FormatTime.hpp"
#include "widgets/dialogs/MoltorinoDialogTheme.hpp"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>

namespace chatterino {
namespace {

QStringList notePresets()
{
    QStringList presets =
        getSettings()->unbanRequestNotePresets.getValue().split(
            QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (auto &preset : presets)
    {
        preset = preset.trimmed();
    }
    presets.removeAll(QString{});
    if (presets.isEmpty())
    {
        presets = {QStringLiteral("Denied, hate speech"),
                   QStringLiteral("Denied, ban evasion"),
                   QStringLiteral("Approved")};
    }
    return presets;
}

void saveNotePresets(const QStringList &presets)
{
    getSettings()->unbanRequestNotePresets = presets.join(QLatin1Char('\n'));
}

bool scopesNeedRelogin()
{
    if (!getApp())
    {
        return false;
    }
    auto &manager = getApp()->getAccounts()->twitch;
    if (!manager.validatedScopesKnown())
    {
        return false;
    }
    // Listing works with read or manage. Resolving needs manage, and manage
    // already includes listing, so a token with manage is not missing anything.
    return !manager.currentTokenHasScope(
        QStringLiteral("moderator:manage:unban_requests"));
}

class UnbanRequestHelperDialog : public QDialog
{
public:
    UnbanRequestHelperDialog(QString channelId, QString channelLogin,
                             QString focusId, QWidget *parent)
        : QDialog(parent)
        , channelId_(std::move(channelId))
        , channelLogin_(std::move(channelLogin))
        , focusId_(std::move(focusId))
        , preview_(unbanRequestPreviewEnabled())
    {
        this->setWindowTitle(this->channelLogin_.isEmpty()
                                 ? QStringLiteral("Unban requests")
                                 : QStringLiteral("Unban requests — #%1")
                                       .arg(this->channelLogin_));
        this->setMinimumSize(520, 560);
        this->resize(560, 640);

        auto *layout = new QVBoxLayout(this);
        this->hint_ = new QLabel(this);
        this->hint_->setWordWrap(true);
        this->hint_->setObjectName(QStringLiteral("SecondaryText"));
        layout->addWidget(this->hint_);

        this->list_ = new QListWidget(this);
        this->list_->setMaximumHeight(140);
        this->list_->setSelectionMode(QAbstractItemView::SingleSelection);
        layout->addWidget(this->list_);

        this->requestLabel_ = new QLabel(this);
        this->requestLabel_->setWordWrap(true);
        this->banLabel_ = new QLabel(this);
        this->banLabel_->setWordWrap(true);
        this->messagesLabel_ = new QLabel(this);
        this->messagesLabel_->setWordWrap(true);
        this->accountLabel_ = new QLabel(this);
        this->accountLabel_->setWordWrap(true);
        layout->addWidget(this->requestLabel_);
        layout->addWidget(this->banLabel_);
        layout->addWidget(this->messagesLabel_);
        layout->addWidget(this->accountLabel_);

        auto *noteRow = new QHBoxLayout();
        this->notes_ = new QComboBox(this);
        this->notes_->setEditable(true);
        for (const auto &preset : notePresets())
        {
            this->notes_->addItem(preset);
        }
        this->notes_->setCurrentIndex(-1);
        if (auto *edit = this->notes_->lineEdit())
        {
            edit->clear();
            edit->setPlaceholderText(QStringLiteral("Optional note"));
        }
        auto *remember = new QPushButton(QStringLiteral("Remember note"), this);
        noteRow->addWidget(this->notes_, 1);
        noteRow->addWidget(remember);
        layout->addLayout(noteRow);

        auto *buttons = new QHBoxLayout();
        this->approve_ = new QPushButton(QStringLiteral("Approve"), this);
        this->deny_ = new QPushButton(QStringLiteral("Deny"), this);
        buttons->addStretch();
        buttons->addWidget(this->approve_);
        buttons->addWidget(this->deny_);
        layout->addLayout(buttons);

        this->status_ = new QLabel(this);
        this->status_->setWordWrap(true);
        layout->addWidget(this->status_);

        QObject::connect(this->list_, &QListWidget::currentRowChanged, this,
                         [this](int row) {
                             this->showRow(row);
                         });
        QObject::connect(this->list_, &QListWidget::itemChanged, this,
                         [this](QListWidgetItem *) {
                             this->setBusy(false);
                         });
        QObject::connect(remember, &QPushButton::clicked, this, [this] {
            this->rememberNote();
        });
        QObject::connect(this->approve_, &QPushButton::clicked, this, [this] {
            this->resolveSelected(true);
        });
        QObject::connect(this->deny_, &QPushButton::clicked, this, [this] {
            this->resolveSelected(false);
        });

        this->setStyleSheet(moltorinoDialogStyleSheet());
        installMoltorinoDialogTheme(this);
        this->refreshHint();
        this->reload();
    }

private:
    void refreshHint()
    {
        if (this->preview_)
        {
            this->hint_->setText(
                QStringLiteral("Preview only. Nothing is sent to Twitch."));
            return;
        }
        if (scopesNeedRelogin())
        {
            this->hint_->setText(
                QStringLiteral("Re-login to Alpharino to use unban requests."));
            return;
        }
        this->hint_->clear();
    }

    void rememberNote()
    {
        const auto text = this->notes_->currentText().trimmed();
        if (text.isEmpty())
        {
            return;
        }
        if (this->notes_->findText(text) < 0)
        {
            this->notes_->addItem(text);
        }
        QStringList presets;
        for (int i = 0; i < this->notes_->count(); ++i)
        {
            presets.push_back(this->notes_->itemText(i));
        }
        saveNotePresets(presets);
    }

    void setBusy(bool busy)
    {
        const bool ready = !busy && !this->checkedRequests().isEmpty();
        this->approve_->setEnabled(ready);
        this->deny_->setEnabled(ready);
        this->list_->setEnabled(!busy);
        this->notes_->setEnabled(!busy);
    }

    QVector<HelixUnbanRequest> checkedRequests() const
    {
        QVector<HelixUnbanRequest> chosen;
        for (int i = 0; i < this->list_->count(); ++i)
        {
            const auto *item = this->list_->item(i);
            if (item->checkState() != Qt::Checked)
            {
                continue;
            }
            const auto id = item->data(Qt::UserRole).toString();
            for (const auto &request : this->requests_)
            {
                if (request.id == id)
                {
                    chosen.push_back(request);
                    break;
                }
            }
        }
        return chosen;
    }

    void reload()
    {
        this->requests_.clear();
        this->list_->clear();
        if (this->preview_)
        {
            HelixUnbanRequest first;
            first.id = QStringLiteral("preview-1");
            first.userLogin = QStringLiteral("viewer_one");
            first.userName = QStringLiteral("viewer_one");
            first.userId = QStringLiteral("1001");
            first.text = QStringLiteral(
                "Sorry, I was joking with chat. Can I come back?");
            first.createdAt = QStringLiteral("2026-12-14T18:04:00Z");
            HelixUnbanRequest second;
            second.id = QStringLiteral("preview-2");
            second.userLogin = QStringLiteral("viewer_two");
            second.userName = QStringLiteral("viewer_two");
            second.userId = QStringLiteral("1002");
            second.text = QStringLiteral("Wrong account, that wasn't me.");
            second.createdAt = QStringLiteral("2026-12-14T19:11:00Z");
            this->requests_ = {first, second};
            this->fillList();
            return;
        }
        if (this->channelId_.isEmpty())
        {
            this->status_->setText(
                QStringLiteral("This channel has no pending list yet."));
            this->showRow(-1);
            return;
        }
        this->status_->setText(QStringLiteral("Loading unban requests…"));
        const QPointer<UnbanRequestHelperDialog> self(this);
        fetchPendingUnbanRequests(
            this->channelId_, {},
            [self](QVector<HelixUnbanRequest> requests) {
                if (!self)
                {
                    return;
                }
                self->requests_ = std::move(requests);
                self->status_->clear();
                self->fillList();
            },
            [self](QString error) {
                if (!self)
                {
                    return;
                }
                self->status_->setText(error);
                self->showRow(-1);
            });
    }

    void fillList()
    {
        const QSignalBlocker blocker(this->list_);
        this->list_->clear();
        int focus = 0;
        for (int i = 0; i < this->requests_.size(); ++i)
        {
            const auto &request = this->requests_.at(i);
            const auto name = request.userName.isEmpty() ? request.userLogin
                                                         : request.userName;
            auto *item = new QListWidgetItem(name, this->list_);
            item->setData(Qt::UserRole, request.id);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            if (!this->focusId_.isEmpty() && request.id == this->focusId_)
            {
                focus = i;
            }
        }
        if (this->list_->count() == 0)
        {
            this->status_->setText(
                QStringLiteral("No pending unban requests."));
            this->showRow(-1);
            return;
        }
        for (int i = 0; i < this->list_->count(); ++i)
        {
            this->list_->item(i)->setCheckState(i == focus ? Qt::Checked
                                                           : Qt::Unchecked);
        }
        this->list_->setCurrentRow(focus);
        this->showRow(focus);
    }

    void showRow(int row)
    {
        ++this->detailGeneration_;
        this->accountAge_.clear();
        this->counts_.clear();
        this->bannedBy_.clear();
        this->bannedAt_.clear();
        this->reason_.clear();
        this->bannedMessage_.clear();
        this->baseline_ = false;
        this->recent_.clear();
        this->setBusy(false);
        if (row < 0 || row >= this->requests_.size())
        {
            this->requestLabel_->setText(
                QStringLiteral("No request selected."));
            this->banLabel_->clear();
            this->messagesLabel_->clear();
            this->accountLabel_->clear();
            this->setBusy(true);
            return;
        }
        const auto request = this->requests_.at(row);
        const auto name =
            request.userName.isEmpty() ? request.userLogin : request.userName;
        this->requestLabel_->setText(
            QStringLiteral("%1\n%2").arg(name, request.text));
        this->banLabel_->setText(QStringLiteral("Loading ban context…"));
        this->messagesLabel_->setText(
            QStringLiteral("Loading recent messages…"));
        this->accountLabel_->setText(QStringLiteral("Loading account…"));
        if (this->preview_)
        {
            this->fillPreview(request);
            return;
        }
        this->loadAccount(request);
        this->loadModeration(request);
        this->loadLogs(request);
        this->loadBaseline(request);
    }

    void fillPreview(const HelixUnbanRequest &request)
    {
        const bool first = request.id == QStringLiteral("preview-1");
        this->bannedAt_ = QStringLiteral("2026-12-14 18:02");
        this->bannedBy_ = QStringLiteral("moderator_example");
        this->reason_ = first ? QStringLiteral("hate speech")
                              : QStringLiteral("ban evasion");
        this->baseline_ = first;
        this->bannedMessage_ = first
                                   ? QStringLiteral("you people are the worst")
                                   : QStringLiteral("this is my other account");
        this->recent_ = {
            QStringLiteral("2026-12-14 17:40  hey chat"),
            QStringLiteral("2026-12-14 17:51  that play was wild"),
            QStringLiteral("2026-12-14 18:01  ") + this->bannedMessage_,
        };
        this->accountAge_ = QStringLiteral("Created 2019-04-02 (7 years)");
        this->counts_ = QStringLiteral("Timeouts: 2. Bans: 1.");
        this->paintDetail();
    }

    void paintDetail()
    {
        QStringList ban;
        if (!this->bannedAt_.isEmpty() || !this->bannedBy_.isEmpty())
        {
            ban.push_back(QStringLiteral("Banned %1 by %2")
                              .arg(this->bannedAt_.isEmpty()
                                       ? QStringLiteral("at an unknown time")
                                       : this->bannedAt_,
                                   this->bannedBy_.isEmpty()
                                       ? QStringLiteral("an unknown moderator")
                                       : this->bannedBy_));
        }
        if (!this->reason_.isEmpty())
        {
            ban.push_back(QStringLiteral("Reason: %1").arg(this->reason_));
        }
        if (!this->bannedMessage_.isEmpty())
        {
            ban.push_back((this->baseline_
                               ? QStringLiteral("AutoMod Baseline: %1")
                               : QStringLiteral("Message: %1"))
                              .arg(this->bannedMessage_));
        }
        this->banLabel_->setText(ban.isEmpty()
                                     ? QStringLiteral("No ban context found.")
                                     : ban.join(QStringLiteral("\n")));

        if (this->recent_.isEmpty())
        {
            this->messagesLabel_->setText(
                QStringLiteral("No logged messages before this ban."));
        }
        else
        {
            this->messagesLabel_->setText(
                QStringLiteral("Last messages:\n%1")
                    .arg(this->recent_.join(QStringLiteral("\n"))));
        }

        QStringList account;
        if (!this->accountAge_.isEmpty())
        {
            account.push_back(this->accountAge_);
        }
        if (!this->counts_.isEmpty())
        {
            account.push_back(this->counts_);
        }
        this->accountLabel_->setText(
            account.isEmpty() ? QStringLiteral("Account details unavailable.")
                              : account.join(QStringLiteral(". ")));
    }

    void loadAccount(const HelixUnbanRequest &request)
    {
        if (request.userId.isEmpty())
        {
            return;
        }
        const auto generation = this->detailGeneration_;
        const QPointer<UnbanRequestHelperDialog> self(this);
        getHelix()->getUserById(
            request.userId,
            [self, generation](const HelixUser &user) {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                auto created =
                    QDateTime::fromString(user.createdAt, Qt::ISODate);
                if (!created.isValid())
                {
                    created = QDateTime::fromString(user.createdAt,
                                                    Qt::ISODateWithMs);
                }
                if (!created.isValid())
                {
                    self->paintDetail();
                    return;
                }
                const auto age = formatLongFriendlyDuration(
                    created, QDateTime::currentDateTimeUtc());
                self->accountAge_ =
                    QStringLiteral("Created %1 (%2)")
                        .arg(created.toLocalTime().date().toString(Qt::ISODate),
                             age);
                self->paintDetail();
            },
            [self, generation] {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                self->paintDetail();
            });
    }

    void loadModeration(const HelixUnbanRequest &request)
    {
        const auto auth = MoltorinoAuth::resolveModerationToken(
            this->channelId_, this->channelLogin_);
        if (!auth.hasToken() || request.userId.isEmpty())
        {
            this->counts_ =
                QStringLiteral("Timeout and ban counts unavailable");
            this->paintDetail();
            return;
        }
        const auto generation = this->detailGeneration_;
        const QPointer<UnbanRequestHelperDialog> self(this);
        TwitchGql::getUnbanRequestUserContext(
            this->channelId_, request.userId, auth.token,
            [self, generation](GqlUnbanRequestUserContext context) {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                self->bannedBy_ = context.bannedByLogin;
                auto when =
                    QDateTime::fromString(context.bannedAt, Qt::ISODate);
                if (!when.isValid())
                {
                    when = QDateTime::fromString(context.bannedAt,
                                                 Qt::ISODateWithMs);
                }
                if (when.isValid())
                {
                    self->bannedAt_ = when.toLocalTime().toString(
                        QStringLiteral("yyyy-MM-dd HH:mm"));
                }
                self->counts_ = QStringLiteral("Timeouts: %1. Bans: %2.")
                                    .arg(std::max(context.timeoutCount, 0))
                                    .arg(std::max(context.banCount, 0));
                if (context.user.createdAt.size() > 0 &&
                    self->accountAge_.isEmpty())
                {
                    auto created = QDateTime::fromString(context.user.createdAt,
                                                         Qt::ISODate);
                    if (created.isValid())
                    {
                        self->accountAge_ =
                            QStringLiteral("Created %1 (%2)")
                                .arg(created.toLocalTime().date().toString(
                                         Qt::ISODate),
                                     formatLongFriendlyDuration(
                                         created,
                                         QDateTime::currentDateTimeUtc()));
                    }
                }
                self->paintDetail();
            },
            [self, generation, userId = request.userId](const QString &) {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                TwitchGql::getViewerCardModerationCounts(
                    self->channelId_, userId,
                    MoltorinoAuth::resolveModerationToken(self->channelId_,
                                                          self->channelLogin_)
                        .token,
                    [self, generation](int timeouts, int bans) {
                        if (!self || generation != self->detailGeneration_)
                        {
                            return;
                        }
                        self->counts_ =
                            QStringLiteral("Timeouts: %1. Bans: %2.")
                                .arg(std::max(timeouts, 0))
                                .arg(std::max(bans, 0));
                        self->paintDetail();
                    },
                    [](const QString &) {});
            });
    }

    void loadLogs(const HelixUnbanRequest &request)
    {
        if (this->channelLogin_.isEmpty() || request.userLogin.isEmpty())
        {
            return;
        }
        const auto generation = this->detailGeneration_;
        const QPointer<UnbanRequestHelperDialog> self(this);
        const auto channel = this->channelLogin_;
        const auto user = request.userLogin;
        const auto userId = request.userId;
        public_logs::loadMonths(
            channel, user, userId,
            [self, generation, channel,
             user](QVector<public_logs::Month> months) {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                if (months.isEmpty())
                {
                    self->paintDetail();
                    return;
                }
                public_logs::loadPage(
                    channel, user, months.front(), 0, 40, true,
                    [self, generation](public_logs::Page page) {
                        if (!self || generation != self->detailGeneration_)
                        {
                            return;
                        }
                        self->applyLogPage(page);
                    },
                    [self, generation](public_logs::Status, QString) {
                        if (!self || generation != self->detailGeneration_)
                        {
                            return;
                        }
                        self->paintDetail();
                    });
            },
            [self, generation](public_logs::Status, QString) {
                if (!self || generation != self->detailGeneration_)
                {
                    return;
                }
                self->paintDetail();
            });
    }

    void applyLogPage(const public_logs::Page &page)
    {
        const public_logs::ModLine *ban = nullptr;
        for (const auto &line : page.moderation)
        {
            if (!line.isBan || !line.at.isValid())
            {
                continue;
            }
            if (ban == nullptr || line.at > ban->at)
            {
                ban = &line;
            }
        }
        const public_logs::ChatLine *beforeBan = nullptr;
        QVector<const public_logs::ChatLine *> chats;
        for (const auto &line : page.messages)
        {
            if (line.text.trimmed().isEmpty() || !line.sentAt.isValid())
            {
                continue;
            }
            chats.push_back(&line);
            if (ban != nullptr && line.sentAt < ban->at &&
                (beforeBan == nullptr || line.sentAt > beforeBan->sentAt))
            {
                beforeBan = &line;
            }
        }
        std::sort(chats.begin(), chats.end(),
                  [](const public_logs::ChatLine *left,
                     const public_logs::ChatLine *right) {
                      return left->sentAt > right->sentAt;
                  });
        if (chats.size() > 10)
        {
            chats.resize(10);
        }
        std::reverse(chats.begin(), chats.end());
        this->recent_.clear();
        for (const auto *line : chats)
        {
            this->recent_.push_back(line->sentAt.toLocalTime().toString(
                                        QStringLiteral("yyyy-MM-dd HH:mm")) +
                                    QStringLiteral("  ") +
                                    line->text.simplified());
        }
        if (ban != nullptr)
        {
            if (this->bannedAt_.isEmpty())
            {
                this->bannedAt_ = ban->at.toLocalTime().toString(
                    QStringLiteral("yyyy-MM-dd HH:mm"));
            }
            if (this->reason_.isEmpty())
            {
                this->reason_ = ban->reason;
            }
            if (beforeBan != nullptr && this->bannedMessage_.isEmpty())
            {
                this->bannedMessage_ = beforeBan->text.simplified();
            }
        }
        this->paintDetail();
    }

    void loadBaseline(const HelixUnbanRequest &request)
    {
        QString error;
        const auto config = loadBaselineServiceConfig(&error);
        if (!config)
        {
            return;
        }
        const auto generation = this->detailGeneration_;
        const QPointer<UnbanRequestHelperDialog> self(this);
        const auto user = request.userLogin;
        const auto userId = request.userId;
        const auto channel = this->channelLogin_;
        const auto channelId = this->channelId_;
        requestBaselineBans(*config, [self, generation, user, userId, channel,
                                      channelId](
                                         BaselineBansResponse response) {
            if (!self || generation != self->detailGeneration_ || !response.ok)
            {
                return;
            }
            const BaselineBan *chosen = nullptr;
            for (const auto &ban : response.bans)
            {
                const bool sameUser =
                    ban.userLogin.compare(user, Qt::CaseInsensitive) == 0 ||
                    (!userId.isEmpty() && ban.userId == userId);
                const bool sameChannel =
                    ban.channelLogin.compare(channel, Qt::CaseInsensitive) ==
                        0 ||
                    (!channelId.isEmpty() && ban.channelId == channelId);
                if (!sameUser || !sameChannel ||
                    ban.message.trimmed().isEmpty())
                {
                    continue;
                }
                if (chosen == nullptr || ban.ts > chosen->ts)
                {
                    chosen = &ban;
                }
            }
            if (chosen == nullptr)
            {
                return;
            }
            self->baseline_ = true;
            self->bannedMessage_ = chosen->message.simplified();
            if (self->reason_.isEmpty() && !chosen->error.isEmpty())
            {
                self->reason_ = chosen->error;
            }
            self->paintDetail();
        });
    }

    void resolveSelected(bool approve)
    {
        const auto chosen = this->checkedRequests();
        if (chosen.isEmpty())
        {
            return;
        }
        const auto verb =
            approve ? QStringLiteral("Approve") : QStringLiteral("Deny");
        const auto count = chosen.size();
        QStringList names;
        for (const auto &request : chosen)
        {
            names.push_back(request.userName.isEmpty() ? request.userLogin
                                                       : request.userName);
        }
        auto who = names.join(QStringLiteral(", "));
        if (who.size() > 180)
        {
            who = who.left(177) + QStringLiteral("...");
        }
        const auto note = this->notes_->currentText().trimmed();
        QStringList info;
        info.push_back(
            count == 1
                ? QStringLiteral("1 request will be resolved.")
                : QStringLiteral("%1 requests will be resolved.").arg(count));
        info.push_back(who);
        if (!note.isEmpty())
        {
            info.push_back(note);
        }
        if (this->preview_)
        {
            info.push_back(QStringLiteral("Preview only. Nothing was sent."));
        }

        QMessageBox box(this);
        box.setWindowTitle(verb);
        box.setText(
            count == 1
                ? QStringLiteral("%1 1 unban request?").arg(verb)
                : QStringLiteral("%1 %2 unban requests?").arg(verb).arg(count));
        box.setInformativeText(info.join(QStringLiteral("\n")));
        box.setStandardButtons(QMessageBox::Cancel | QMessageBox::Ok);
        box.setDefaultButton(QMessageBox::Cancel);
        if (box.exec() != QMessageBox::Ok)
        {
            return;
        }
        if (this->preview_)
        {
            this->status_->setText(
                QStringLiteral("Preview only. Nothing was sent."));
            return;
        }
        this->setBusy(true);
        this->resolveAt(chosen, approve, 0, 0, {});
    }

    void resolveAt(const QVector<HelixUnbanRequest> &chosen, bool approve,
                   int index, int done, const QString &firstError)
    {
        if (index >= chosen.size())
        {
            if (done == 0 && !firstError.isEmpty())
            {
                this->status_->setText(firstError);
            }
            else if (!firstError.isEmpty())
            {
                this->status_->setText(QStringLiteral("Resolved %1. %2")
                                           .arg(done)
                                           .arg(firstError));
            }
            else
            {
                this->status_->setText(
                    QStringLiteral("Resolved %1.").arg(done));
            }
            this->fillList();
            this->setBusy(false);
            return;
        }

        const auto id = chosen.at(index).id;
        const QPointer<UnbanRequestHelperDialog> self(this);
        resolveUnbanRequest(
            this->channelId_, {}, id,
            approve ? QStringLiteral("approved") : QStringLiteral("denied"),
            this->notes_->currentText(),
            [self, chosen, approve, index, done, firstError, id] {
                if (!self)
                {
                    return;
                }
                for (int i = 0; i < self->requests_.size(); ++i)
                {
                    if (self->requests_.at(i).id == id)
                    {
                        self->requests_.removeAt(i);
                        break;
                    }
                }
                self->resolveAt(chosen, approve, index + 1, done + 1,
                                firstError);
            },
            [self, chosen, approve, index, done, firstError](QString error) {
                if (!self)
                {
                    return;
                }
                self->resolveAt(chosen, approve, index + 1, done,
                                firstError.isEmpty() ? error : firstError);
            });
    }

    QString channelId_;
    QString channelLogin_;
    QString focusId_;
    bool preview_ = false;
    uint64_t detailGeneration_ = 0;
    QVector<HelixUnbanRequest> requests_;
    QString accountAge_;
    QString counts_;
    QString bannedBy_;
    QString bannedAt_;
    QString reason_;
    QString bannedMessage_;
    bool baseline_ = false;
    QStringList recent_;

    QLabel *hint_ = nullptr;
    QListWidget *list_ = nullptr;
    QLabel *requestLabel_ = nullptr;
    QLabel *banLabel_ = nullptr;
    QLabel *messagesLabel_ = nullptr;
    QLabel *accountLabel_ = nullptr;
    QComboBox *notes_ = nullptr;
    QPushButton *approve_ = nullptr;
    QPushButton *deny_ = nullptr;
    QLabel *status_ = nullptr;
};

}  // namespace

bool unbanRequestPreviewEnabled()
{
    return qEnvironmentVariableIsSet("ALPHARINO_MOCK_UNBAN");
}

UnbanRequestLinkTarget parseUnbanRequestLink(const QString &value)
{
    const auto parts = value.split(QLatin1Char('\n'));
    UnbanRequestLinkTarget target;
    if (parts.size() >= 1)
    {
        target.channelId = parts.at(0);
    }
    if (parts.size() >= 2)
    {
        target.channelLogin = parts.at(1);
    }
    if (parts.size() >= 3)
    {
        target.requestId = parts.at(2);
    }
    return target;
}

void showUnbanRequestHelper(const QString &channelId,
                            const QString &channelLogin, QWidget *parent,
                            const QString &focusRequestId)
{
    auto *dialog = new UnbanRequestHelperDialog(channelId, channelLogin,
                                                focusRequestId, parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

void addUnbanRequestNotice(const QString &broadcasterId,
                           const QString &userLogin, const QString &userName,
                           const QString &requestId)
{
    if (!getApp() || broadcasterId.isEmpty() || requestId.isEmpty())
    {
        return;
    }
    auto channel = getApp()->getTwitch()->getChannelOrEmptyByID(broadcasterId);
    if (!channel || channel->isEmpty())
    {
        return;
    }
    const auto shown = userName.isEmpty() ? userLogin : userName;
    if (shown.isEmpty())
    {
        return;
    }
    const auto phrase = QStringLiteral("Unban request from %1").arg(shown);
    MessageBuilder builder;
    builder->flags.set(MessageFlag::System);
    builder->flags.set(MessageFlag::DoNotTriggerNotification);
    builder->messageText = phrase;
    builder->searchText = phrase;
    builder.emplace<TimestampElement>();
    builder.emplace<TextElement>(QStringLiteral("Unban request from "),
                                 MessageElementFlag::Text,
                                 MessageColor::System);
    const auto link = broadcasterId + QLatin1Char('\n') + channel->getName() +
                      QLatin1Char('\n') + requestId;
    builder
        .emplace<TextElement>(shown, MessageElementFlag::Text,
                              MessageColor::Link)
        ->setLink({Link::OpenUnbanRequest, link});
    channel->addMessage(builder.release(), MessageContext::Original);
}

}  // namespace chatterino
