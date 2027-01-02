#include "bookorbit_page.h"
#include "app/reader/settings/connections.h"
#include "library/arrangement.h"
#include "library_action_button.h"
#include "library_search_edit.h"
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
#include <QGuiApplication>
#include <QInputMethod>
#include <QLabel>
#include <QPainter>
#include <QPixmap>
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
    const auto cell = [this](ui::ControlIcon icon, const char *name, const char *label) {
        auto *button = new ui::CellButton(icon, this);
        button->setObjectName(name);
        button->setProperty("themed_icon", true);
        button->setAccessibleName(strings::get(label));
        button->setRule(Qt::LeftEdge);
        return button;
    };
    search = cell(ui::ControlIcon::Search, "bookOrbitSearch", "library.search");
    closeSearch = cell(ui::ControlIcon::Close, "bookOrbitCloseSearch", "library.close_search");
    query = new LibrarySearchEdit(this);
    query->setObjectName("bookOrbitSearchQuery");
    query->setMaxLength(128);
    query->setPlaceholderText(strings::get("library.search_placeholder"));
    query->setInputMethodHints(Qt::ImhNoPredictiveText);
    ui::setLook(query,
                ui::looks::font(chrome::queryText).unedged().padded(0).filled(ui::Tone::Paper));
    query->hide();
    closeSearch->hide();
    const char *filterNames[] = { "bookOrbitFilterAll", "bookOrbitFilterThere",
                                  "bookOrbitFilterMissing" };
    const char *filterLabels[] = { "bookorbit.filter_all", "bookorbit.filter_there",
                                   "bookorbit.filter_missing" };
    for (int i = 0; i < 3; ++i) {
        auto *segment = new ui::Button(strings::get(filterLabels[i]), this);
        segment->setObjectName(filterNames[i]);
        segment->setCheckable(true);
        segment->setFocusPolicy(Qt::NoFocus);
        ui::setLook(segment, ui::looks::segment(i == 0));
        filters.append(segment);
        connect(segment, &QPushButton::clicked, this, [this, i] {
            filter = Filter(i);
            page = 0;
            update();
        });
    }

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
    connect(search, &QPushButton::clicked, this, [this] { setSearching(true); });
    connect(closeSearch, &QPushButton::clicked, this, [this] { setSearching(false); });
    connect(query, &QLineEdit::textChanged, this, [this] {
        page = 0;
        update();
    });
    connect(query, &QLineEdit::returnPressed, this, [this] { hideKeyboard(); });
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
        for (const auto &key : listedBooks())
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
    filter = Filter::All;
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
    if (searching)
        setSearching(false);
    else
        showList(false);
    return true;
}

void BookOrbitPage::showList(bool value)
{
    setSearching(false);
    listing = value;
    title->setText(strings::get(listing ? "bookorbit.books" : "upload.bulk_menu"));
    for (QWidget *widget : QVector<QWidget *>{ openList, syncAll, repairAll, account, sendData })
        widget->setVisible(!listing);
    for (QWidget *widget : QVector<QWidget *>{ search, heading, explanation, select, clear, send,
                                               sync, repair, pager })
        widget->setVisible(listing);
    for (auto *segment : filters)
        segment->setVisible(listing);
    for (auto *row : rows)
        row->hide();
    if (listing)
        check();
    else
        arrange();
    this->QWidget::update();
}

void BookOrbitPage::setSearching(bool value)
{
    if (searching == value)
        return;
    searching = value;
    query->setVisible(value);
    closeSearch->setVisible(value);
    search->setVisible(listing && !value);
    title->setVisible(!value);
    if (radioCell)
        radioCell->setVisible(!value);
    if (value) {
        if (!keyboard && keyboardFactory) {
            keyboard = keyboardFactory(this, query);
            if (keyboard) {
                if (auto *panel = keyboard->panelWidget()) {
                    panel->installEventFilter(this);
                    keyboard->setSubmitText(strings::get("library.show_results"));
                } else {
                    keyboard->setSubmitText(strings::get("search_panel.search"));
                }
                keyboard->submitted = [this] { hideKeyboard(); };
            }
        }
        query->setFocus();
        if (keyboard) {
            keyboard->place();
            keyboard->show();
        } else {
            QGuiApplication::inputMethod()->show();
        }
    } else {
        hideKeyboard();
        query->clear();
    }
    page = 0;
    update();
}

void BookOrbitPage::hideKeyboard()
{
    ui::clearQueryFocus(query);
    if (keyboard)
        keyboard->hide();
    else
        QGuiApplication::inputMethod()->hide();
}

void BookOrbitPage::setKeyboardFactory(KeyboardFactory factory)
{
    setSearching(false);
    keyboard.reset();
    keyboardFactory = std::move(factory);
}

void BookOrbitPage::setConnections(reader::Connections *switches)
{
    radios = switches;
    if (switches && !radioCell) {
        radioCell = new reader::ConnectionsCell(this);
        radioCell->setObjectName("bookOrbitConnections");
        connect(radioCell.data(), &QPushButton::clicked, this, [this] {
            if (radios) {
                setSearching(false);
                radios->open(parentWidget());
            }
        });
    }
    if (!radioCell)
        return;
    radioCell->setVisible(switches && !searching);
    if (switches)
        switches->attach(radioCell);
    arrange();
}

QStringList BookOrbitPage::listedBooks() const
{
    const auto text = searching ? query->text().trimmed() : QString();
    QSet<QString> found;
    if (!text.isEmpty())
        for (const auto *book :
             library::arrange(index, { Sort::Title, library::Filter::All, text }))
            found.insert(book->key);
    // Without an answer from the server there is nothing to filter by.
    const auto wanted = status == Status::Known ? filter : Filter::All;
    QStringList listed;
    for (const auto &key : keys)
        if ((text.isEmpty() || found.contains(key))
            && (wanted == Filter::All || present.contains(key) == (wanted == Filter::OnServer)))
            listed << key;
    return listed;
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
    const auto listed = listedBooks();
    explanation->setText(!problem.isEmpty() ? problem
                                            : strings::get(keys.isEmpty() ? "upload.no_books"
                                                                   : listed.isEmpty()
                                                                   ? "bookorbit.no_match"
                                                                   : "bookorbit.actions_help"));
    for (int i = 0; i < filters.size(); ++i) {
        filters[i]->setEnabled(i == 0 || status == Status::Known);
        filters[i]->setChecked(i == int(status == Status::Known ? filter : Filter::All));
    }
    // Without an answer the first button asks again.
    const bool unknown = status == Status::Unknown;
    select->setText(strings::get(unknown ? "bookorbit.check_again" : "bookorbit.select_missing"));
    bool selectable = false;
    for (const auto &key : listed)
        selectable = selectable || !present.contains(key);
    select->setEnabled(!keys.isEmpty() && (unknown || (status == Status::Known && selectable)));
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

bool BookOrbitPage::eventFilter(QObject *object, QEvent *event)
{
    if (searching && keyboard && object == keyboard->panelWidget()
        && (event->type() == QEvent::Show || event->type() == QEvent::Hide
            || event->type() == QEvent::Move || event->type() == QEvent::Resize))
        arrange();
    return ui::Panel::eventFilter(object, event);
}

void BookOrbitPage::resizeEvent(QResizeEvent *)
{
    arrange();
    if (keyboard)
        keyboard->place();
}

void BookOrbitPage::hideEvent(QHideEvent *event)
{
    setSearching(false);
    ui::Panel::hideEvent(event);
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
    int right = width();
    if (radioCell && !radioCell->isHidden()) {
        const int cell = qMax(int(chrome::cellWidth), radioCell->sizeHint().width());
        right -= cell;
        radioCell->setGeometry(right, 0, cell, bar);
    }
    if (listing) {
        right -= chrome::cellWidth;
        (searching ? closeSearch : search)->setGeometry(right, 0, chrome::cellWidth, bar);
    }
    const int left = chrome::cellWidth + chrome::inset;
    title->setGeometry(left, 0, qMax(1, right - left - chrome::inset), bar);
    query->setGeometry(chrome::cellWidth, 0, qMax(1, right - chrome::cellWidth), bar);
    query->setTextMargins(chrome::inset, 0, chrome::inset, 0);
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

ui::DescribedOption *BookOrbitPage::addRow()
{
    const int index = rows.size();
    auto *row = new ui::DescribedOption(QStringLiteral(" "), QStringLiteral(" "), this);
    row->setObjectName(QStringLiteral("bookOrbitRow%1").arg(index));
    styleOption(row, true);
    auto *thumbnail = new QLabel;
    thumbnail->setAlignment(Qt::AlignCenter);
    row->setPreview(thumbnail, { ui::px(84), ui::px(126) });
    connect(row, &QCheckBox::toggled, this, [this, index](bool checked) {
        const auto key = index < shown.size() ? shown.at(index) : QString();
        if (key.isEmpty())
            return;
        if (checked)
            chosen.insert(key);
        else
            chosen.remove(key);
        update();
    });
    rows.append(row);
    covers.append(thumbnail);
    return row;
}

void BookOrbitPage::arrangeList()
{
    const int gap = ui::metrics::spacing::row, inset = chrome::inset, inner = width() - 2 * inset;
    const int segmentHeight = filters.first()->sizeHint().height();
    const int third = inner / 3;
    for (int i = 0; i < filters.size(); ++i)
        filters[i]->setGeometry(inset + i * third, chrome::actionHeight + gap,
                                i == 2 ? inner - 2 * third : third, segmentHeight);
    const int headingTop = chrome::actionHeight + segmentHeight + 2 * gap;
    heading->setGeometry(0, headingTop, width(), ui::metrics::list::headerHeight);
    const int top = headingTop + ui::metrics::list::headerHeight;
    // A widget keyboard covers the actions and the pager.
    const auto *panel = searching && keyboard ? keyboard->panelWidget() : nullptr;
    const bool typing = panel && panel->isVisible();
    for (QWidget *widget :
         QVector<QWidget *>{ explanation, select, clear, send, sync, repair, pager })
        widget->setVisible(!typing);
    int bottom = typing ? panel->y() : height();
    if (!typing) {
        // From the bottom: pages, the actions in two rows, then what they do.
        const int buttonHeight = send->sizeHint().height();
        bottom -= chrome::actionHeight;
        pager->setGeometry(0, bottom, width(), chrome::actionHeight);
        bottom -= buttonHeight + gap;
        const int column = (inner - 2 * gap) / 3;
        send->setGeometry(inset, bottom, column, buttonHeight);
        sync->setGeometry(inset + column + gap, bottom, column, buttonHeight);
        repair->setGeometry(inset + 2 * (column + gap), bottom, inner - 2 * (column + gap),
                            buttonHeight);
        bottom -= buttonHeight + gap;
        const int half = (inner - gap) / 2;
        select->setGeometry(inset, bottom, half, buttonHeight);
        clear->setGeometry(inset + half + gap, bottom, inner - half - gap, buttonHeight);
        const int textHeight = explanation->heightForWidth(inner);
        bottom -= textHeight + gap;
        explanation->setGeometry(inset, bottom, inner, textHeight);
        bottom -= gap;
    }

    if (rows.isEmpty())
        addRow();
    const int rowHeight = qMax(1, rows.first()->heightForWidth(width()));
    const int perPage = qMax(1, (bottom - top) / rowHeight);
    while (rows.size() < perPage)
        addRow();
    const auto listed = listedBooks();
    const int pages = qMax(1, (listed.size() + perPage - 1) / perPage);
    page = qBound(0, page, pages - 1);
    shown = listed.mid(page * perPage, perPage);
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
        if (found && cover && covers[i]->property("book").toString() != key) {
            const auto image = cover(*book);
            covers[i]->setPixmap(QPixmap::fromImage(image.scaled(
                    ui::px(84), ui::px(126), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
            covers[i]->setProperty("book", key);
        }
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
