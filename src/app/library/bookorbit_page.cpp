#include "bookorbit_page.h"
#include "library/library_index.h"
#include "library_action_button.h"
#include "support/strings.h"
#include "ui/controls/buttons/button.h"
#include "ui/controls/buttons/cell_button.h"
#include "ui/controls/icons.h"
#include "ui/controls/labels/interface_label.h"
#include "ui/controls/options/described_option.h"
#include "ui/controls/paging.h"
#include "ui/controls/rows/list_header.h"
#include "ui/controls/rows/list_row.h"
#include "ui/style/look.h"
#include "ui/style/metrics.h"
#include <QFileInfo>
#include <QPainter>
#include <QPointer>
#include <QPushButton>

namespace kobalt::library {
namespace chrome = ui::metrics::chrome;
using Action = BookOrbitHooks::Action;

namespace {
void styleOption(ui::DescribedOption *option, bool leading)
{
    auto look = option->presentation();
    look.indicator = ui::DescribedOption::Indicator::Square;
    look.leadingIndicator = leading;
    look.dividers = Qt::BottomEdge;
    look.horizontalInset = chrome::inset;
    look.labelPixels = chrome::labelText;
    look.descriptionPixels = chrome::descriptionText;
    look.indicatorSize = { chrome::checkSize, chrome::checkSize };
    look.minimumRowHeight = chrome::optionHeight;
    option->setPresentation(look);
}

ui::ListRow *menuRow(QWidget *parent, const char *name, const char *title, const char *detail)
{
    auto *row = new ui::ListRow(parent);
    row->setObjectName(name);
    row->setTitle(strings::get(title));
    row->setDetail(strings::get(detail));
    return row;
}
} // namespace

BookOrbitPage::BookOrbitPage(const Index &index, const BookOrbitHooks &hooks, QWidget *parent)
    : ui::Panel(parent), index(index), hooks(hooks)
{
    setObjectName("libraryBookOrbit");
    back = new ui::CellButton(ui::ControlIcon::Back, this, chrome::backIcon);
    back->setObjectName("bookOrbitBack");
    back->setRule(Qt::RightEdge);
    back->setAccessibleName(strings::get("library.back"));
    title = new ui::InterfaceLabel(this);
    title->setTextFormat(Qt::PlainText);
    ui::setTreeLook(title, ui::looks::brand(chrome::titleText).transparent());

    openList = menuRow(this, "bookOrbitBooks", "bookorbit.books", "bookorbit.books_description");
    openList->setAccessory(ui::ListRow::Chevron{});
    syncAll = menuRow(this, "bookOrbitSyncAll", "bookorbit.sync_all", "bookorbit.sync_description");
    repairAll = menuRow(this, "bookOrbitRepairAll", "bookorbit.repair_all",
                        "bookorbit.repair_description");
    account = menuRow(this, "bookOrbitSettings", "bookorbit.settings",
                      "bookorbit.settings_description");
    account->setAccessory(ui::ListRow::Chevron{});
    sendData = new ui::DescribedOption(strings::get("bookorbit.send_data"),
                                       strings::get("bookorbit.send_data_description"), this);
    sendData->setObjectName("bookOrbitSendData");
    styleOption(sendData, false);

    heading = new ui::ListHeader(this);
    explanation = new ui::InterfaceLabel(this);
    explanation->setWordWrap(true);
    explanation->setTextFormat(Qt::PlainText);
    ui::setTreeLook(explanation,
                    ui::looks::font(chrome::descriptionText).captionInk().transparent());
    select = libraryActionButton(this, {}, "bookOrbitSelect", false);
    clear = libraryActionButton(this, strings::get("bookorbit.clear"), "bookOrbitClear", false);
    send = libraryActionButton(this, {}, "bookOrbitSend", true);
    sync = libraryActionButton(this, {}, "bookOrbitSync", false);
    repair = libraryActionButton(this, {}, "bookOrbitRepair", false);
    pager = new ui::PagerBar(this, "libraryBookOrbit");
    pager->onTurn(this, [this](int direction) {
        page = pager->turnTarget(direction);
        arrange();
    });

    connect(back, &QPushButton::clicked, this, [this] {
        if (!goBack())
            hide();
    });
    connect(openList, &QPushButton::clicked, this, [this] { showList(true); });
    connect(syncAll, &QPushButton::clicked, this, [this] { runOnAll(Action::Sync); });
    connect(repairAll, &QPushButton::clicked, this, [this] { runOnAll(Action::Repair); });
    connect(account, &QPushButton::clicked, this, [this] {
        if (settingsRequested)
            settingsRequested();
    });
    connect(sendData, &QCheckBox::toggled, this, [this](bool checked) {
        if (this->hooks.setSendsData && !this->hooks.setSendsData(checked))
            sendData->setChecked(!checked);
    });
    connect(select, &QPushButton::clicked, this, [this] {
        if (status == Status::Unknown)
            return check();
        for (const auto &key : keys)
            if (!present.contains(key))
                chosen.insert(key);
        update();
    });
    connect(clear, &QPushButton::clicked, this, [this] {
        chosen.clear();
        update();
    });
    connect(send, &QPushButton::clicked, this, [this] { run(Action::Send); });
    connect(sync, &QPushButton::clicked, this, [this] { run(Action::Sync); });
    connect(repair, &QPushButton::clicked, this, [this] { run(Action::Repair); });
    hide();
}

void BookOrbitPage::open()
{
    chosen.clear();
    page = 0;
    if (hooks.sendsData) {
        // Qt 5.2 has no QSignalBlocker.
        sendData->blockSignals(true);
        sendData->setChecked(hooks.sendsData());
        sendData->blockSignals(false);
    }
    showList(false);
}

void BookOrbitPage::refresh()
{
    if (listing)
        check();
}

bool BookOrbitPage::goBack()
{
    if (!listing)
        return false;
    showList(false);
    return true;
}

void BookOrbitPage::showList(bool value)
{
    listing = value;
    title->setText(strings::get(listing ? "bookorbit.books" : "upload.bulk_menu"));
    for (QWidget *widget : QVector<QWidget *>{ openList, syncAll, repairAll, account, sendData })
        widget->setVisible(!listing);
    for (QWidget *widget :
         QVector<QWidget *>{ heading, explanation, select, clear, send, sync, repair, pager })
        widget->setVisible(listing);
    for (auto *row : rows)
        row->hide();
    if (listing)
        check();
    else
        arrange();
    this->QWidget::update();
}

void BookOrbitPage::check()
{
    keys = hooks.books ? hooks.books() : QStringList();
    problem.clear();
    status = keys.isEmpty() || !hooks.check ? Status::Unknown : Status::Checking;
    update();
    if (status != Status::Checking)
        return;
    // A later question replaces the answer to this one.
    const int asked = ++check_;
    QPointer<BookOrbitPage> guard(this);
    hooks.check(keys, [guard, asked](const QSet<QString> &found, const QString &error) {
        if (!guard || asked != guard->check_)
            return;
        guard->present = found;
        guard->problem = error;
        guard->status = error.isEmpty() ? Status::Known : Status::Unknown;
        guard->update();
    });
}

QStringList BookOrbitPage::chosenBooks(bool onServer) const
{
    QStringList books;
    if (status != Status::Known)
        return books;
    for (const auto &key : keys)
        if (chosen.contains(key) && present.contains(key) == onServer)
            books << key;
    return books;
}

void BookOrbitPage::update()
{
    if (!listing)
        return;
    int missing = 0;
    for (const auto &key : keys)
        missing += !present.contains(key);
    const auto summary = status == Status::Checking ? strings::get("bookorbit.checking")
            : status == Status::Known
            ? strings::get("bookorbit.missing_count").arg(missing).arg(keys.size())
            : strings::get("bookorbit.book_count").arg(keys.size());
    heading->setCaptions(summary, strings::get("bookorbit.column"));
    explanation->setText(
            !problem.isEmpty()
                    ? problem
                    : strings::get(keys.isEmpty() ? "upload.no_books" : "bookorbit.actions_help"));
    // Without an answer the first button asks again.
    const bool unknown = status == Status::Unknown;
    select->setText(strings::get(unknown ? "bookorbit.check_again" : "bookorbit.select_missing"));
    select->setEnabled(!keys.isEmpty() && (unknown || (status == Status::Known && missing)));
    clear->setEnabled(!chosen.isEmpty());
    const int absent = chosenBooks(false).size(), there = chosenBooks(true).size();
    send->setText(strings::get("bookorbit.send").arg(absent));
    sync->setText(strings::get("bookorbit.sync").arg(there));
    repair->setText(strings::get("bookorbit.repair").arg(there));
    send->setEnabled(absent);
    sync->setEnabled(there);
    repair->setEnabled(there);
    arrange();
}

void BookOrbitPage::runOnAll(Action action)
{
    const auto books = hooks.books ? hooks.books() : QStringList();
    const auto name =
            strings::get(action == Action::Sync ? "bookorbit.sync_all" : "bookorbit.repair_all");
    if (books.isEmpty()) {
        if (notice)
            notice(name, strings::get("upload.no_books"));
        return;
    }
    if (!confirm)
        return;
    confirm(name,
            strings::get(action == Action::Sync ? "bookorbit.sync_all_question"
                                                : "bookorbit.repair_all_question")
                    .arg(books.size()),
            strings::get(action == Action::Sync ? "bookorbit.sync_action"
                                                : "bookorbit.repair_action"),
            [this, action, books] {
                if (hooks.run)
                    hooks.run(action, books);
            });
}

void BookOrbitPage::run(Action action)
{
    const auto books = chosenBooks(action != Action::Send);
    if (books.isEmpty() || !hooks.run)
        return;
    for (const auto &key : books)
        chosen.remove(key);
    update();
    hooks.run(action, books);
}

void BookOrbitPage::resizeEvent(QResizeEvent *)
{
    arrange();
}

void BookOrbitPage::paintEvent(QPaintEvent *event)
{
    ui::Panel::paintEvent(event);
    QPainter painter(this);
    painter.fillRect(0, chrome::actionHeight - chrome::heavyRule, width(), chrome::heavyRule,
                     palette().color(QPalette::WindowText));
}

void BookOrbitPage::arrange()
{
    const int bar = chrome::actionHeight - chrome::heavyRule;
    back->setGeometry(0, 0, chrome::cellWidth, bar);
    title->setGeometry(chrome::cellWidth + chrome::inset, 0,
                       qMax(1, width() - chrome::cellWidth - 2 * chrome::inset), bar);
    if (listing)
        arrangeList();
    else
        arrangeMenu();
}

void BookOrbitPage::arrangeMenu()
{
    int y = chrome::actionHeight;
    for (auto *row : { openList, syncAll, repairAll }) {
        row->setGeometry(0, y, width(), ui::metrics::list::twoLines);
        y += ui::metrics::list::twoLines;
    }
    const int optionHeight = sendData->heightForWidth(width());
    sendData->setGeometry(0, y, width(), optionHeight);
    y += optionHeight;
    account->setGeometry(0, y, width(), ui::metrics::list::twoLines);
}

void BookOrbitPage::arrangeList()
{
    heading->setGeometry(0, chrome::actionHeight, width(), ui::metrics::list::headerHeight);
    const int top = chrome::actionHeight + ui::metrics::list::headerHeight;
    // From the bottom: pages, the actions in two rows, then what they do.
    const int gap = ui::metrics::spacing::row, inset = chrome::inset;
    const int buttonHeight = send->sizeHint().height(), inner = width() - 2 * inset;
    int bottom = height() - chrome::actionHeight;
    pager->setGeometry(0, bottom, width(), chrome::actionHeight);
    bottom -= buttonHeight + gap;
    const int third = (inner - 2 * gap) / 3;
    send->setGeometry(inset, bottom, third, buttonHeight);
    sync->setGeometry(inset + third + gap, bottom, third, buttonHeight);
    repair->setGeometry(inset + 2 * (third + gap), bottom, inner - 2 * (third + gap), buttonHeight);
    bottom -= buttonHeight + gap;
    const int half = (inner - gap) / 2;
    select->setGeometry(inset, bottom, half, buttonHeight);
    clear->setGeometry(inset + half + gap, bottom, inner - half - gap, buttonHeight);
    const int textHeight = explanation->heightForWidth(inner);
    bottom -= textHeight + gap;
    explanation->setGeometry(inset, bottom, inner, textHeight);
    bottom -= gap;

    if (rows.isEmpty()) {
        auto *row = new ui::DescribedOption(QStringLiteral(" "), QStringLiteral(" "), this);
        styleOption(row, true);
        rows.append(row);
    }
    const int rowHeight = qMax(1, rows.first()->heightForWidth(width()));
    const int perPage = qMax(1, (bottom - top) / rowHeight);
    while (rows.size() < perPage) {
        auto *row = new ui::DescribedOption(QStringLiteral(" "), QStringLiteral(" "), this);
        styleOption(row, true);
        rows.append(row);
    }
    for (int i = 0; i < rows.size(); ++i) {
        if (rows[i]->property("bound").toBool())
            continue;
        rows[i]->setProperty("bound", true);
        rows[i]->setObjectName(QStringLiteral("bookOrbitRow%1").arg(i));
        connect(rows[i], &QCheckBox::toggled, this, [this, i](bool checked) {
            const auto key = i < shown.size() ? shown.at(i) : QString();
            if (key.isEmpty())
                return;
            if (checked)
                chosen.insert(key);
            else
                chosen.remove(key);
            update();
        });
    }
    const int pages = qMax(1, (keys.size() + perPage - 1) / perPage);
    page = qBound(0, page, pages - 1);
    shown = keys.mid(page * perPage, perPage);
    for (int i = 0; i < rows.size(); ++i) {
        auto *row = rows[i];
        if (i >= shown.size()) {
            row->hide();
            continue;
        }
        const auto key = shown.at(i);
        const auto book = index.books.constFind(key);
        const bool found = book != index.books.constEnd();
        const auto author = found ? book->author : QString();
        row->setText(found ? book->displayTitle() : QFileInfo(key).completeBaseName());
        row->setDescription(author.isEmpty() ? QFileInfo(key).fileName() : author);
        row->setValue(strings::get(status == Status::Checking          ? "bookorbit.state_checking"
                                           : status == Status::Unknown ? "bookorbit.state_unknown"
                                           : present.contains(key)     ? "bookorbit.state_there"
                                                                   : "bookorbit.state_missing"));
        row->blockSignals(true);
        row->setChecked(chosen.contains(key));
        row->blockSignals(false);
        row->setGeometry(0, top + i * rowHeight, width(), rowHeight);
        row->show();
    }
    pager->setPage(page, pages, {}, true);
    const int used = shown.size() * rowHeight;
    pager->setBlankArea({ inset, top + used, qMax(1, inner), qMax(0, bottom - top - used) });
}
} // namespace kobalt::library
