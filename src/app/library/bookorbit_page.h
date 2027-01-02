#pragma once
#include "library/library_index.h"
#include "platform/api/keyboard_controller.h"
#include "ui/controls/panel.h"
#include <QHash>
#include <QImage>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QVector>
#include <functional>
#include <memory>

class QLabel;
class QLineEdit;
class QPushButton;

namespace kobalt::reader {
class Connections;
class ConnectionsCell;
} // namespace kobalt::reader

namespace kobalt::ui {
class Button;
class CellButton;
class DescribedOption;
class ListHeader;
class ListRow;
class PagerBar;
} // namespace kobalt::ui

namespace kobalt::library {
// What the BookOrbit pages ask of the host, which owns files and requests.
struct BookOrbitHooks
{
    enum class Action { Send, Sync, Repair };

    // The books on the shelf that can be sent, by title.
    std::function<QStringList()> books;
    // Asks the server which of them it has.
    std::function<void(const QStringList &keys,
                       std::function<void(QSet<QString> present, QString error)> done)>
            check;
    std::function<void(Action action, const QStringList &keys)> run;
    std::function<bool()> sendsData;
    std::function<bool(bool)> setSendsData;
};

// Everything about BookOrbit in one place: a menu of what can be done, and a
// list of books that shows which of them the server already has.
class BookOrbitPage final : public ui::Panel
{
public:
    BookOrbitPage(const Index &index, const BookOrbitHooks &hooks, QWidget *parent);
    // Shows the menu.
    void open();
    // Asks again, after books were sent or synced.
    void refresh();
    void setKeyboardFactory(KeyboardFactory factory);
    // Shows the Wi-Fi state in the header. Null without switches.
    void setConnections(reader::Connections *switches);
    // The thumbnail of a book, drawn when it has no cover.
    std::function<QImage(const Book &)> cover;
    // One step up. False from the menu itself.
    bool goBack();
    std::function<void()> settingsRequested;
    // Asks before running an action on every book.
    std::function<void(const QString &title, const QString &message, const QString &action,
                       std::function<void()> chosen)>
            confirm;
    std::function<void(const QString &title, const QString &message)> notice;

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
    void resizeEvent(QResizeEvent *) override;
    void hideEvent(QHideEvent *) override;
    void paintEvent(QPaintEvent *event) override;

private:
    enum class Status { Checking, Known, Unknown };
    enum class Filter { All, OnServer, Missing };

    void setSearching(bool value);
    void hideKeyboard();
    // The books that pass the search and the filter.
    QStringList listedBooks() const;
    ui::DescribedOption *addRow();

    void showList(bool shown);
    void check();
    void update();
    void arrange();
    void arrangeMenu();
    void arrangeList();
    void runOnAll(BookOrbitHooks::Action action);
    void run(BookOrbitHooks::Action action);
    // The chosen books the server has, or the ones it lacks.
    QStringList chosenBooks(bool present) const;

    const Index &index;
    const BookOrbitHooks &hooks;
    ui::CellButton *back, *search, *closeSearch;
    QLineEdit *query;
    QVector<ui::Button *> filters;
    QVector<QLabel *> covers;
    QPointer<reader::ConnectionsCell> radioCell;
    QPointer<reader::Connections> radios;
    KeyboardFactory keyboardFactory;
    std::unique_ptr<KeyboardController> keyboard;
    Filter filter = Filter::All;
    bool searching = false;
    QLabel *title, *explanation;
    ui::ListRow *openList, *syncAll, *repairAll, *account;
    ui::DescribedOption *sendData;
    ui::ListHeader *heading;
    QVector<ui::DescribedOption *> rows;
    ui::Button *select, *clear, *send, *sync, *repair;
    ui::PagerBar *pager;
    QStringList keys, shown;
    QSet<QString> chosen, present;
    Status status = Status::Unknown;
    QString problem;
    bool listing = false;
    int page = 0, check_ = 0;
};
} // namespace kobalt::library
