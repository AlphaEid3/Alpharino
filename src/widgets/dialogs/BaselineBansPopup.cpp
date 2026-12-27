// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/BaselineBansPopup.hpp"

#include "Application.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "widgets/dialogs/MoltorinoDialogTheme.hpp"
#include "widgets/Window.hpp"

#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStringList>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

namespace chatterino {
namespace {

enum Column : int {
    TimeColumn = 0,
    ChannelColumn,
    UserColumn,
    MessageColumn,
    ResultColumn,
    ActionColumn,
    ColumnCount,
};

QString channelKey(const BaselineBan &ban)
{
    if (!ban.channelLogin.isEmpty())
    {
        return ban.channelLogin;
    }
    return ban.channelId;
}

QString displayChannel(const BaselineBan &ban)
{
    const auto key = channelKey(ban);
    if (!key.isEmpty())
    {
        return key;
    }
    return QStringLiteral("(unknown)");
}

QString displayUser(const BaselineBan &ban)
{
    if (!ban.userLogin.isEmpty())
    {
        return ban.userLogin;
    }
    if (!ban.userId.isEmpty())
    {
        return ban.userId;
    }
    return QStringLiteral("(unknown)");
}

QString resultLabel(const BaselineBan &ban)
{
    if (ban.unbanned)
    {
        return QStringLiteral("Unbanned");
    }
    if (ban.banOk)
    {
        return QStringLiteral("Banned");
    }
    if (ban.error.isEmpty())
    {
        return QStringLiteral("Failed");
    }
    return QStringLiteral("Failed: %1").arg(ban.error);
}

QString formatLocalTime(const QString &timestamp)
{
    auto text = timestamp.trimmed();
    if (text.isEmpty())
    {
        return {};
    }

    const int dot = text.indexOf(QLatin1Char('.'));
    if (dot >= 0)
    {
        int end = dot + 1;
        while (end < text.size() && text.at(end).isDigit())
        {
            ++end;
        }
        const int digits = end - (dot + 1);
        if (digits > 3)
        {
            text.remove(dot + 4, digits - 3);
        }
    }

    auto parsed = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (!parsed.isValid())
    {
        parsed = QDateTime::fromString(text, Qt::ISODate);
    }
    if (!parsed.isValid())
    {
        return timestamp;
    }
    if (parsed.timeSpec() == Qt::LocalTime)
    {
        parsed.setTimeSpec(Qt::UTC);
    }
    return QLocale().toString(parsed.toLocalTime(), QLocale::ShortFormat);
}

QString previewText(QString text)
{
    text.replace(QLatin1Char('\n'), QLatin1Char(' '));
    text.replace(QLatin1Char('\r'), QLatin1Char(' '));
    constexpr int limit = 180;
    if (text.size() <= limit)
    {
        return text;
    }
    return text.left(limit).trimmed() + QStringLiteral("…");
}

bool matchesText(const BaselineBan &ban, const QString &needle)
{
    if (needle.isEmpty())
    {
        return true;
    }
    return ban.userLogin.contains(needle, Qt::CaseInsensitive) ||
           ban.userId.contains(needle, Qt::CaseInsensitive) ||
           ban.message.contains(needle, Qt::CaseInsensitive) ||
           ban.channelLogin.contains(needle, Qt::CaseInsensitive) ||
           ban.channelId.contains(needle, Qt::CaseInsensitive);
}

QTableWidgetItem *readOnlyItem(const QString &text, const QString &banId)
{
    auto *cell = new QTableWidgetItem(text);
    cell->setData(Qt::UserRole, banId);
    cell->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
    cell->setToolTip(text);
    cell->setTextAlignment(Qt::AlignLeft | Qt::AlignTop);
    return cell;
}

}  // namespace

QPointer<BaselineBansPopup> BaselineBansPopup::openPopup_;

void BaselineBansPopup::showPopup(QWidget *parent)
{
    if (openPopup_ != nullptr)
    {
        openPopup_->refresh();
        openPopup_->showNormal();
        openPopup_->raise();
        openPopup_->activateWindow();
        return;
    }

    if (parent == nullptr)
    {
        if (auto *windows = getApp()->getWindows())
        {
            parent = &windows->getMainWindow();
        }
    }

    auto *popup = new BaselineBansPopup(parent);
    popup->setAttribute(Qt::WA_DeleteOnClose);
    openPopup_ = popup;
    popup->show();
}

BaselineBansPopup::BaselineBansPopup(QWidget *parent)
    : BasePopup(BaseWindow::DisableLayoutSave, parent)
    , alive_(std::make_shared<std::atomic<bool>>(true))
{
    this->setWindowTitle(QStringLiteral("AutoMod Baseline bans"));
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->setAutoFillBackground(true);
    this->setAttribute(Qt::WA_WindowPropagation);
    this->setMinimumSize(720, 420);
    this->resize(980, 640);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 12, 12, 12);
    layout->setSpacing(8);

    this->statusLabel_ = new QLabel(QStringLiteral("Loading…"), this);
    this->statusLabel_->setWordWrap(true);
    this->statusLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(this->statusLabel_);

    this->filterEdit_ = new QLineEdit(this);
    this->filterEdit_->setPlaceholderText(
        QStringLiteral("Filter by user, message, or channel"));
    this->filterEdit_->setClearButtonEnabled(true);

    this->channelFilter_ = new QComboBox(this);
    this->channelFilter_->setMinimumWidth(160);
    this->channelFilter_->addItem(QStringLiteral("All channels"), QString());

    this->refreshButton_ = new QPushButton(QStringLiteral("Refresh"), this);
    this->refreshButton_->setAutoDefault(false);

    auto *filters = new QHBoxLayout();
    filters->setSpacing(8);
    filters->addWidget(this->filterEdit_, 1);
    filters->addWidget(this->channelFilter_);
    filters->addWidget(this->refreshButton_);
    layout->addLayout(filters);

    this->table_ = new QTableWidget(this);
    this->table_->setColumnCount(ColumnCount);
    this->table_->setHorizontalHeaderLabels({
        QStringLiteral("Time"),
        QStringLiteral("Channel"),
        QStringLiteral("Username"),
        QStringLiteral("Message"),
        QStringLiteral("Result"),
        QString(),
    });
    auto *header = this->table_->horizontalHeader();
    header->setSectionResizeMode(TimeColumn, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ChannelColumn, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(UserColumn, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(MessageColumn, QHeaderView::Stretch);
    header->setSectionResizeMode(ResultColumn, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(ActionColumn, QHeaderView::Fixed);
    header->resizeSection(ActionColumn, 96);
    header->setStretchLastSection(false);
    header->setHighlightSections(false);
    this->table_->verticalHeader()->hide();
    this->table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    this->table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    this->table_->setSelectionMode(QAbstractItemView::SingleSelection);
    this->table_->setAlternatingRowColors(true);
    this->table_->setWordWrap(true);
    this->table_->setTextElideMode(Qt::ElideNone);
    this->table_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    this->table_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    this->table_->setContextMenuPolicy(Qt::CustomContextMenu);
    this->table_->setSortingEnabled(false);
    layout->addWidget(this->table_, 1);

    QObject::connect(this->refreshButton_, &QPushButton::clicked, this, [this] {
        this->refresh();
    });
    QObject::connect(this->filterEdit_, &QLineEdit::textChanged, this, [this] {
        this->applyFilters();
    });
    QObject::connect(this->channelFilter_, &QComboBox::currentIndexChanged,
                     this, [this] {
                         this->applyFilters();
                     });
    QObject::connect(
        this->table_, &QWidget::customContextMenuRequested, this,
        [this](const QPoint &pos) {
            const auto index = this->table_->indexAt(pos);
            if (!index.isValid())
            {
                return;
            }
            const auto *cell = this->table_->item(index.row(), TimeColumn);
            if (cell == nullptr)
            {
                return;
            }
            const auto id = cell->data(Qt::UserRole).toString();
            if (id.isEmpty())
            {
                return;
            }
            this->table_->selectRow(index.row());
            this->showCopyMenu(this->table_->viewport()->mapToGlobal(pos), id);
        });

    this->rowResizeTimer_ = new QTimer(this);
    this->rowResizeTimer_->setSingleShot(true);
    this->rowResizeTimer_->setInterval(60);
    QObject::connect(this->rowResizeTimer_, &QTimer::timeout, this, [this] {
        this->table_->resizeRowsToContents();
    });
    QObject::connect(header, &QHeaderView::sectionResized, this,
                     [this](int, int, int) {
                         this->rowResizeTimer_->start();
                     });

    this->refreshTimer_ = new QTimer(this);
    this->refreshTimer_->setInterval(30 * 1000);
    QObject::connect(this->refreshTimer_, &QTimer::timeout, this, [this] {
        this->refresh();
    });

    this->setStyleSheet(moltorinoDialogStyleSheet());
    this->applyTheme();
    this->refreshTimer_->start();
    this->refresh();
}

BaselineBansPopup::~BaselineBansPopup()
{
    if (this->alive_)
    {
        this->alive_->store(false);
    }
    if (this->refreshTimer_ != nullptr)
    {
        this->refreshTimer_->stop();
    }
    if (this->rowResizeTimer_ != nullptr)
    {
        this->rowResizeTimer_->stop();
    }
}

void BaselineBansPopup::themeChangedEvent()
{
    BasePopup::themeChangedEvent();
    this->applyTheme();
}

void BaselineBansPopup::showEvent(QShowEvent *event)
{
    if (!this->positioned_)
    {
        this->positioned_ = true;
        if (QWidget *owner = this->parentWidget())
        {
            const auto position =
                owner->window()->geometry().center() - this->rect().center();
            this->moveTo(position, widgets::BoundsChecking::DesiredPosition);
        }
        this->filterEdit_->setFocus();
    }
    BasePopup::showEvent(event);
}

void BaselineBansPopup::applyTheme()
{
    if (this->theme == nullptr)
    {
        return;
    }
    applyMoltorinoDialogPalette(this, *this->theme);
}

void BaselineBansPopup::refresh()
{
    this->actionError_.clear();
    if (this->refreshTimer_ != nullptr)
    {
        this->refreshTimer_->start();
    }
    const auto generation = ++this->refreshGeneration_;

    QString configError;
    const auto config = loadBaselineServiceConfig(&configError);
    if (!config)
    {
        this->statusLine_ = configError;
        this->bansError_.clear();
        this->bans_.clear();
        this->updateStatusLabel();
        this->rebuildTable();
        return;
    }

    if (this->statusLine_.isEmpty())
    {
        this->statusLine_ = QStringLiteral("Loading…");
        this->updateStatusLabel();
    }

    const auto gate = this->alive_;
    requestBaselineStatus(
        *config, [this, generation, gate](BaselineStatusResponse response) {
            if (!gate->load() || generation != this->refreshGeneration_)
            {
                return;
            }
            this->statusLine_ = std::move(response.line);
            this->updateStatusLabel();
        });
    requestBaselineBans(
        *config, [this, generation, gate](BaselineBansResponse response) {
            if (!gate->load() || generation != this->refreshGeneration_)
            {
                return;
            }
            this->applyBans(std::move(response));
        });
}

void BaselineBansPopup::applyBans(BaselineBansResponse response)
{
    if (!response.ok)
    {
        this->bansError_ = response.error;
        this->updateStatusLabel();
        return;
    }

    for (auto &ban : response.bans)
    {
        const bool serverUnbanned = ban.unbanned;
        if (this->unbannedIds_.contains(ban.id))
        {
            ban.unbanned = true;
        }
        if (serverUnbanned)
        {
            this->unbannedIds_.remove(ban.id);
        }
    }

    this->bansError_.clear();
    this->bans_ = std::move(response.bans);
    this->rebuildTable();
    this->updateStatusLabel();
}

void BaselineBansPopup::updateStatusLabel()
{
    QStringList lines;
    if (!this->statusLine_.isEmpty())
    {
        lines.append(this->statusLine_);
    }
    if (!this->bansError_.isEmpty() && this->bansError_ != this->statusLine_)
    {
        lines.append(this->bansError_);
    }
    if (!this->actionError_.isEmpty() && !lines.contains(this->actionError_))
    {
        lines.append(this->actionError_);
    }
    if (lines.isEmpty())
    {
        lines.append(QStringLiteral("Loading…"));
    }
    this->statusLabel_->setText(lines.join(QStringLiteral("\n")));
}

void BaselineBansPopup::rebuildTable()
{
    const int scroll = this->table_->verticalScrollBar()->value();
    this->table_->setUpdatesEnabled(false);
    this->table_->setRowCount(0);
    this->table_->setRowCount(this->bans_.size());

    for (int row = 0; row < this->bans_.size(); ++row)
    {
        const auto &ban = this->bans_.at(row);
        const auto user = displayUser(ban);
        const auto result = resultLabel(ban);
        this->table_->setItem(row, TimeColumn,
                              readOnlyItem(formatLocalTime(ban.ts), ban.id));
        this->table_->setItem(row, ChannelColumn,
                              readOnlyItem(displayChannel(ban), ban.id));
        this->table_->setItem(row, UserColumn, readOnlyItem(user, ban.id));
        auto *message = readOnlyItem(ban.message, ban.id);
        message->setToolTip(ban.message.isEmpty()
                                ? QStringLiteral("No message text")
                                : ban.message);
        this->table_->setItem(row, MessageColumn, message);
        this->table_->setItem(row, ResultColumn, readOnlyItem(result, ban.id));
        this->table_->setItem(row, ActionColumn, readOnlyItem({}, ban.id));

        auto *button = new QPushButton(QStringLiteral("Unban"), this->table_);
        button->setAutoDefault(false);
        button->setProperty("banId", ban.id);
        const bool busy = this->pendingUnbans_.contains(ban.id);
        button->setEnabled(!ban.unbanned && !busy);
        if (ban.unbanned)
        {
            button->setToolTip(QStringLiteral("Already unbanned"));
        }
        button->setContextMenuPolicy(Qt::CustomContextMenu);
        const auto id = ban.id;
        QObject::connect(button, &QPushButton::clicked, this, [this, id] {
            this->confirmUnban(id);
        });
        QObject::connect(button, &QWidget::customContextMenuRequested, this,
                         [this, id, button](const QPoint &pos) {
                             this->showCopyMenu(button->mapToGlobal(pos), id);
                         });
        this->table_->setCellWidget(row, ActionColumn, button);
    }

    this->syncChannelFilter();
    this->applyFilters();
    this->table_->resizeRowsToContents();
    this->table_->setUpdatesEnabled(true);
    this->table_->verticalScrollBar()->setValue(scroll);
    this->applyTheme();
}

void BaselineBansPopup::syncChannelFilter()
{
    const auto selected = this->channelFilter_->currentData().toString();
    QSignalBlocker blocker(this->channelFilter_);
    this->channelFilter_->clear();
    this->channelFilter_->addItem(QStringLiteral("All channels"), QString());

    QStringList channels;
    for (const auto &ban : this->bans_)
    {
        const auto key = channelKey(ban);
        if (key.isEmpty())
        {
            continue;
        }
        bool found = false;
        for (const auto &existing : channels)
        {
            if (existing.compare(key, Qt::CaseInsensitive) == 0)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            channels.append(key);
        }
    }
    channels.sort(Qt::CaseInsensitive);
    for (const auto &channel : channels)
    {
        this->channelFilter_->addItem(channel, channel);
    }

    int restore = 0;
    if (!selected.isEmpty())
    {
        const auto flags = Qt::MatchFixedString;
        const int found =
            this->channelFilter_->findData(selected, Qt::UserRole, flags);
        if (found >= 0)
        {
            restore = found;
        }
    }
    this->channelFilter_->setCurrentIndex(restore);
}

void BaselineBansPopup::applyFilters()
{
    if (this->table_ == nullptr ||
        this->table_->rowCount() != this->bans_.size())
    {
        return;
    }

    const auto needle = this->filterEdit_->text().trimmed();
    const auto channel = this->channelFilter_->currentData().toString();
    for (int row = 0; row < this->bans_.size(); ++row)
    {
        const auto &ban = this->bans_.at(row);
        bool hide = false;
        if (!channel.isEmpty() &&
            channelKey(ban).compare(channel, Qt::CaseInsensitive) != 0)
        {
            hide = true;
        }
        if (!matchesText(ban, needle))
        {
            hide = true;
        }
        this->table_->setRowHidden(row, hide);
    }
}

const BaselineBan *BaselineBansPopup::banById(const QString &id) const
{
    for (const auto &ban : this->bans_)
    {
        if (ban.id == id)
        {
            return &ban;
        }
    }
    return nullptr;
}

void BaselineBansPopup::confirmUnban(const QString &id)
{
    const auto *ban = this->banById(id);
    if (ban == nullptr || ban->unbanned || this->pendingUnbans_.contains(id))
    {
        return;
    }

    const auto name = displayUser(*ban);
    const auto channel = displayChannel(*ban);
    const auto title = QStringLiteral("Unban %1").arg(name);
    QString body = channel == QStringLiteral("(unknown)")
                       ? QStringLiteral("Unban %1?").arg(name)
                       : QStringLiteral("Unban %1 in #%2?").arg(name, channel);
    if (!ban->message.isEmpty())
    {
        body += QStringLiteral("\n\n%1").arg(previewText(ban->message));
    }

    const auto gate = this->alive_;
    auto *box = new QMessageBox(QMessageBox::Question, title, body,
                                QMessageBox::NoButton, this);
    QPointer<QMessageBox> confirmation(box);
    auto *unbanButton =
        box->addButton(QStringLiteral("Unban"), QMessageBox::AcceptRole);
    auto *cancelButton = box->addButton(QMessageBox::Cancel);
    box->setDefaultButton(cancelButton);
    box->setEscapeButton(cancelButton);
    installMoltorinoDialogTheme(box);
    box->exec();
    if (!gate->load() || confirmation.isNull())
    {
        return;
    }
    const bool confirmed = confirmation->clickedButton() == unbanButton;
    delete confirmation;
    if (!confirmed || this->banById(id) == nullptr)
    {
        return;
    }

    QString configError;
    const auto config = loadBaselineServiceConfig(&configError);
    if (!config)
    {
        this->actionError_ = configError;
        this->updateStatusLabel();
        return;
    }

    this->pendingUnbans_.insert(id);
    this->setUnbanPending(id, true);
    requestBaselineUnban(
        *config, id, [this, id, gate](BaselineUnbanResponse response) {
            if (!gate->load())
            {
                return;
            }
            this->pendingUnbans_.remove(id);
            if (!response.ok)
            {
                this->setUnbanPending(id, false);
                const auto reason =
                    response.error.isEmpty()
                        ? QStringLiteral("The service did not unban this user.")
                        : response.error;
                this->actionError_ =
                    QStringLiteral("Could not unban: %1").arg(reason);
                this->updateStatusLabel();
                return;
            }
            this->markUnbanned(id);
            this->refresh();
        });
}

void BaselineBansPopup::markUnbanned(const QString &id)
{
    this->unbannedIds_.insert(id);
    this->pendingUnbans_.remove(id);
    for (auto &ban : this->bans_)
    {
        if (ban.id == id)
        {
            ban.unbanned = true;
            break;
        }
    }

    for (int row = 0; row < this->table_->rowCount(); ++row)
    {
        const auto *cell = this->table_->item(row, TimeColumn);
        if (cell == nullptr || cell->data(Qt::UserRole).toString() != id)
        {
            continue;
        }
        const auto label = QStringLiteral("Unbanned");
        if (auto *result = this->table_->item(row, ResultColumn))
        {
            result->setText(label);
            result->setToolTip(label);
        }
        if (auto *button = qobject_cast<QPushButton *>(
                this->table_->cellWidget(row, ActionColumn)))
        {
            button->setEnabled(false);
            button->setToolTip(QStringLiteral("Already unbanned"));
        }
        break;
    }
}

void BaselineBansPopup::setUnbanPending(const QString &id, bool pending)
{
    for (int row = 0; row < this->table_->rowCount(); ++row)
    {
        auto *button = qobject_cast<QPushButton *>(
            this->table_->cellWidget(row, ActionColumn));
        if (button == nullptr || button->property("banId").toString() != id)
        {
            continue;
        }
        const auto *ban = this->banById(id);
        const bool unbanned = ban != nullptr && ban->unbanned;
        button->setEnabled(!pending && !unbanned);
        break;
    }
}

void BaselineBansPopup::copyBan(const QString &id)
{
    const auto *ban = this->banById(id);
    if (ban == nullptr)
    {
        return;
    }
    auto *clipboard = QGuiApplication::clipboard();
    if (clipboard == nullptr)
    {
        return;
    }

    QString name = ban->userLogin.isEmpty() ? ban->userId : ban->userLogin;
    QString text = name;
    if (!ban->message.isEmpty())
    {
        if (!text.isEmpty())
        {
            text += QLatin1Char('\n');
        }
        text += ban->message;
    }
    clipboard->setText(text);
}

void BaselineBansPopup::showCopyMenu(const QPoint &globalPos, const QString &id)
{
    QMenu menu(this);
    if (this->theme != nullptr)
    {
        applyMoltorinoDialogPalette(&menu, *this->theme);
    }
    menu.addAction(QStringLiteral("Copy username and message"), this,
                   [this, id] {
                       this->copyBan(id);
                   });
    menu.exec(globalPos);
}

}  // namespace chatterino
