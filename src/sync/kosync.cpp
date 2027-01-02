#include "kosync.h"
#include "session_outbox.h"
#include "storage/session_places.h"
#include "storage/activity_records.h"
#include <QTimer>
#include <QPointer>
#include <QDate>
#include <QFile>
#include <QFileInfo>
#include <memory>
#include <QJsonArray>
#include "storage/reader_storage.h"
#include "storage/record_writer.h"
#include "support/diagnostics.h"
#include "support/main_thread.h"
#include "support/qt_compat.h"
#include "support/strings.h"
#include <QCryptographicHash>
#include <QFile>
#include <QJsonDocument>
#include <QUuid>
#include <atomic>
#include <utility>
#ifdef Q_OS_ANDROID
#  include "platform/api/background_sync.h"
#endif

namespace kobalt::kosync {
namespace {
std::atomic_bool paused{ false };

QJsonObject &accountOverride()
{
    static QJsonObject account;
    return account;
}
} // namespace

void overrideAccount(const QJsonObject &account)
{
    accountOverride() = account;
}

int readingIntervalMilliseconds(const Schedule &schedule)
{
    const int interval = accountOverride().value("interval_ms").toInt();
    return interval > 0 ? interval : scheduleIntervalMilliseconds(schedule);
}

void pauseAutomatic(bool value)
{
    paused = value;
}

bool automaticPaused()
{
    return paused;
}

namespace {
QString message(const char *key)
{
    return strings::get(key);
}

// Every client writes the account through this one writer, so a client that
// opens later reads the account only after earlier writes finished. Never
// destroyed: a queued write can outlive its client.
storage::RecordWriter &accountWriter()
{
    // Label and timestamp updates own different fields. Keep both pending writes.
    static auto *writer = new storage::RecordWriter(storage::RecordWriter::Delivery::All);
    return *writer;
}

bool validDeviceName(const QString &name)
{
    if (name.size() > 128)
        return false;
    for (const auto ch : name)
        if (ch.category() == QChar::Other_Control)
            return false;
    return true;
}

bool validMatching(const QJsonObject &object)
{
    if (!object.contains("match_method"))
        return true;
    const auto method = object.value("match_method").toString();
    return method == "binary" || method == "filename";
}
} // namespace

QUrl serverUrl(const QString &text)
{
    QUrl url(text.trimmed(), QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http")
        || url.host().isEmpty() || !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment())
        return {};
    auto path = url.path();
    while (path.endsWith('/'))
        path.chop(1);
    url.setPath(path);
    return url;
}

namespace {
QString savedServerText(const QJsonObject &account)
{
    // Older clients saved QUrl's display form, which decodes spaces in paths.
    return account.value("server").toString().replace(' ', QStringLiteral("%20"));
}

bool officialServer(const QUrl &url)
{
    return url.scheme() == "https" && url.host() == "sync.koreader.rocks" && url.port(443) == 443
            && url.path().isEmpty();
}

QString systemLabel(const QString &system)
{
    if (system == "crosspoint")
        return strings::get("crosspoint.system");
    if (system == "koreader")
        return strings::get("kosync.system_koreader");
    if (system == "cwa")
        return strings::get("kosync.system_cwa");
    if (system == "cwng")
        return strings::get("kosync.system_cwng");
    if (system == "grimmory")
        return strings::get("kosync.system_grimmory");
    if (system == "bookorbit")
        return strings::get("kosync.system_bookorbit");
    return {};
}

bool basicSystem(const QString &system)
{
    return system == "cwa" || system == "cwng";
}

int accountSchema(const QByteArray &key)
{
    return key.startsWith("Basic ") ? storage::basicSyncAccountSchema : 1;
}

bool validBasicKey(const QUrl &url, const QString &username, const QByteArray &key)
{
    if (url.scheme() != "https" || username.contains(':') || key.size() > 8192)
        return false;
    const auto encoded = key.mid(6);
    const auto decoded = QByteArray::fromBase64(encoded);
    const auto user = username.toUtf8() + ':';
    return decoded.toBase64() == encoded && decoded.startsWith(user) && decoded.size() > user.size()
            && !decoded.contains('\r') && !decoded.contains('\n') && !decoded.contains('\0');
}

bool validAccount(const QJsonObject &object, const QUrl &url, const QByteArray &key)
{
    if (object.value("schema").toDouble() != accountSchema(key)
        || (!object.value("server").toString().isEmpty() && url.isEmpty())
        || !object.value("server").isString() || !object.value("username").isString()
        || !object.value("key").isString()
        || (!key.isEmpty()
            && (!(key.startsWith("Basic ")
                          ? validBasicKey(url, object.value("username").toString(), key)
                          : detail::hexDigest(key))
                || url.isEmpty() || object.value("username").toString().trimmed().isEmpty()))
        || object.value("device_id").toString().isEmpty() || !object.value("automatic").isBool()
        || (object.contains("device_name")
            && (!object.value("device_name").isString()
                || !validDeviceName(object.value("device_name").toString())))
        || !validMatching(object))
        return false;
    return true;
}
} // namespace

QString Client::serverSystemLabel() const
{
    if (serverType_ == ServerType::Standard)
        return strings::get("kosync.standard");
    if (serverType_ == ServerType::BookOrbit)
        return strings::get("kosync.bookorbit");
    const auto label = systemLabel(serverType_ == ServerType::Automatic && officialServer(server_)
                                           ? QStringLiteral("koreader")
                                           : serverSystem_);
    return label.isEmpty() && signedIn() ? strings::get("kosync.system_compatible") : label;
}

QDateTime Client::lastSync() const
{
#ifdef Q_OS_ANDROID
    const QString identity =
            server() + QChar(0) + username_ + QChar(0) + deviceId_ + QChar(0)
            + QString::fromLatin1(
                    QCryptographicHash::hash(key_, QCryptographicHash::Sha256).toHex());
    const auto stamp = platform::backgroundSyncTimestamp(identity);
    if (stamp > 0 && (!lastSync_.isValid() || stamp > lastSync_.toMSecsSinceEpoch()))
        return QDateTime::fromMSecsSinceEpoch(stamp).toUTC();
#endif
    return lastSync_;
}

QJsonObject Client::deferredAccount() const
{
    // Informational last_sync writes do not revoke queued progress. Account
    // identity and policy edits do. Never copy the authentication key to jobs.
    const auto account = qt::object(
            { { "server", server() },
              { "username", username_ },
              { "device_id", deviceId_ },
              { "device_name", deviceName_ },
              { "key_sha256",
                QString::fromLatin1(
                        QCryptographicHash::hash(key_, QCryptographicHash::Sha256).toHex()) },
              { "automatic", automatic() },
              { "match_method", filenameMatching_ ? "filename" : "binary" },
              { "send_metadata", sendMetadata_ } });
    return qt::object({ { "account_path", accountPath_ }, { "account", account } });
}

Client::Client(QString accountPath, QObject *parent, QNetworkAccessManager *network,
               HostLookup *lookup)
    : QObject(parent), accountPath_(std::move(accountPath)), transport_(*this, network, lookup)
{
    deviceId_ = QUuid::createUuid().toString();
    // Read after any account write that another client queued.
    accountWriter().flush();
    const bool overridden = !accountOverride().isEmpty();
    const auto read = overridden ? storage::JsonRead{ accountOverride(), storage::ReadStatus::Ok }
                                 : storage::readJsonFile(accountPath_);
    if (read.status == storage::ReadStatus::Missing)
        return;
    // A scenario account lives in memory only.
    if (overridden)
        writable_ = false;
    const auto &object = read.object;
    const auto url = serverUrl(savedServerText(object));
    const auto key = object.value("key").toString().toLatin1();
    if (read.status != storage::ReadStatus::Ok || !validAccount(object, url, key)) {
        writable_ = false;
        storageError_ = message("kosync.storage_error");
        return;
    }
    server_ = url;
    username_ = object.value("username").toString();
    key_ = key;
    serverSystem_ = object.value("server_system").toString();
    if (!basicAuth()) {
        const auto type = object.value("server_type").toString();
        if (type == "crosspoint") {
            serverType_ = ServerType::CrossPoint;
            serverSystem_ = type;
        } else if (type == "kosync") {
            serverType_ = ServerType::Standard;
            fallbackPending_ = signedIn() && object.value("crosspoint_fallback").toBool();
            serverSystem_.clear();
        } else if (type == "bookorbit") {
            serverType_ = ServerType::BookOrbit;
            serverSystem_ = type;
        }
    }
    sendKobaltSessions_ = object.value("send_kobalt_sessions").toBool(true);
    sendKoboSessions_ = object.value("send_kobo_sessions").toBool(false);
    deviceId_ = object.value("device_id").toString();
    if (!object.value("automatic").toBool())
        mode_ = object.value("manual_smart_sync").toBool(false) ? Mode::ManualSmartSync
                                                                : Mode::Manual;
    setup_.pending = signedIn() && object.value("setup_pending").toBool();
    if (setup_.pending && object.value("setup_automatic").toBool())
        mode_ = Mode::Automatic;
    manualExplanation_ = object.value("manual_explanation").toBool(true);
    lastSync_ = QDateTime::fromString(object.value("last_sync").toString(), Qt::ISODate);
    deviceName_ = object.value("device_name").toString().trimmed();
    sendDataWithBooks_ = object.value("send_data_with_books").toBool(true);
    koboDeviceName_ = object.value("kobo_device_name").toString().trimmed();
    if (!validDeviceName(koboDeviceName_))
        koboDeviceName_.clear();
    filenameMatching_ = object.value("match_method").toString() == "filename";
    // Optional, and off when missing or invalid. It does not block writes.
    setup_.annotations = object.value("setup_annotations").toBool(true);
    setup_.metadataChosen = object.value("send_metadata").isBool();
    sendMetadata_ = object.value("send_metadata").toBool(setup_.pending && canSyncAnnotations());
    const auto choice = object.value("crosspoint_sync_v2");
    if (canSyncAnnotations() && choice.isBool())
        annotationChoice_ = choice.toBool() ? AnnotationChoice::On : AnnotationChoice::Off;
    // The schedule fields are optional. Invalid values use the defaults and
    // do not block writes, because they only tune background syncs.
    const auto minutes = object.value("sync_interval_minutes");
    if (minutes.isDouble() && minutes.toDouble() == double(minutes.toInt())
        && validScheduleMinutes(minutes.toInt()))
        schedule_.minutes = minutes.toInt();
    schedule_.wakeWifi = object.value("wake_wifi").toBool(false);
    schedule_.onOpen = object.value("sync_on_open").toBool(true);
    schedule_.onSleepWake = object.value("sync_on_sleep_wake").toBool(true);
    schedule_.onClose = object.value("sync_on_close").toBool(true);
    schedule_.autoApplyForward = object.value("auto_apply_forward").toBool(false);
}

Client::~Client() = default;

void Client::cancel()
{
    ++sessionScan_;
    transport_.cancel();
}

namespace {
bool writeAccountFile(const QString &path, const QJsonObject &object)
{
    const auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (bytes.size() > storage::maxJsonBytes)
        return false;
    // Kobo profiles live on FAT, which cannot enforce Unix owner permissions.
    // Private desktop and Android profiles apply them when supported.
    return storage::writeFileAtomically(path, bytes, "kosync-account-write",
                                        QFile::ReadOwner | QFile::WriteOwner);
}

struct Account
{
    QUrl server;
    QString username, deviceId, deviceName, koboDeviceName;
    bool sendDataWithBooks;
    QByteArray key;
    Mode mode;
    bool filenameMatching, sendMetadata, manualExplanation;
    QDateTime lastSync;
    Schedule schedule;
    QString system;
    AnnotationChoice annotationChoice;
    ServerType type;
    bool setupPending, setupAnnotations, metadataChosen;
    bool sendKobaltSessions, sendKoboSessions;
};

// Runs on the writer thread. Fields the client does not know are kept.
bool writeAccount(const QString &path, const Account &account)
{
    const auto previous = storage::readJsonFile(path);
    if (previous.status != storage::ReadStatus::Missing
        && (previous.status != storage::ReadStatus::Ok
            || previous.object.value("schema").toDouble()
                    != accountSchema(previous.object.value("key").toString().toLatin1())
            || !validMatching(previous.object)))
        return false;
    auto object = previous.object;
    if (account.type != ServerType::Standard || account.key.isEmpty()
        || object.value("username").toString() != account.username
        || serverUrl(savedServerText(object)) != account.server)
        object.remove("crosspoint_fallback");
    object["schema"] = accountSchema(account.key);
    object["server"] = account.server.toString(QUrl::EncodeSpaces);
    object["username"] = account.username;
    object["key"] = QString::fromLatin1(account.key);
    if (account.type == ServerType::Automatic)
        object.remove("server_type");
    else
        object["server_type"] = account.type == ServerType::Standard ? QStringLiteral("kosync")
                : account.type == ServerType::BookOrbit              ? QStringLiteral("bookorbit")
                                                                     : QStringLiteral("crosspoint");
    // Only a choice that differs from the default is stored.
    if (account.sendKobaltSessions)
        object.remove("send_kobalt_sessions");
    else
        object["send_kobalt_sessions"] = false;
    if (account.sendKoboSessions)
        object["send_kobo_sessions"] = true;
    else
        object.remove("send_kobo_sessions");
    if (account.system.isEmpty())
        object.remove("server_system");
    else
        object["server_system"] = account.system;
    object["device_id"] = account.deviceId;
    // Older readers and Android background jobs also see an inactive account.
    object["automatic"] = !account.setupPending && account.mode == Mode::Automatic;
    if (account.setupPending) {
        object["setup_pending"] = true;
        object["setup_automatic"] = account.mode == Mode::Automatic;
        object["setup_annotations"] = account.setupAnnotations;
    } else {
        object.remove("setup_pending");
        object.remove("setup_automatic");
        object.remove("setup_annotations");
    }
    object["manual_smart_sync"] = account.mode == Mode::ManualSmartSync;
    object["manual_explanation"] = account.manualExplanation;
    object["match_method"] =
            account.filenameMatching ? QStringLiteral("filename") : QStringLiteral("binary");
    if (account.setupPending && !account.metadataChosen)
        object.remove("send_metadata");
    else
        object["send_metadata"] = account.sendMetadata;
    object.remove("crosspoint_annotations");
    if (account.annotationChoice != AnnotationChoice::Unset)
        object["crosspoint_sync_v2"] = account.annotationChoice == AnnotationChoice::On;
    else
        object.remove("crosspoint_sync_v2");
    if (account.deviceName.isEmpty())
        object.remove("device_name");
    else
        object["device_name"] = account.deviceName;
    if (account.koboDeviceName.isEmpty())
        object.remove("kobo_device_name");
    else
        object["kobo_device_name"] = account.koboDeviceName;
    object["send_data_with_books"] = account.sendDataWithBooks;
    object["sync_interval_minutes"] = account.schedule.minutes;
    object["wake_wifi"] = account.schedule.wakeWifi;
    object["sync_on_open"] = account.schedule.onOpen;
    object["sync_on_sleep_wake"] = account.schedule.onSleepWake;
    object["sync_on_close"] = account.schedule.onClose;
    object["auto_apply_forward"] = account.schedule.autoApplyForward;
    if (account.lastSync.isValid())
        object["last_sync"] = account.lastSync.toUTC().toString(Qt::ISODate);
    else
        object.remove("last_sync");
    return writeAccountFile(path, object);
}
} // namespace

bool Client::save(const QUrl &server, const QString &username, const QByteArray &key, Mode mode,
                  const QDateTime &lastSync, const QString &deviceName, bool filenameMatching,
                  bool sendMetadata, bool manualExplanation, const Schedule &schedule,
                  const QString &system, ServerType type)
{
    if (!writable_)
        return false;
    // Known exception: sign-in and account settings wait for their write, so
    // the page can show a storage error and keep the previous values.
    mainthread::AllowBlocking allow("kosync account settings");
    const Account account{ server,
                           username,
                           deviceId_,
                           deviceName,
                           koboDeviceName_,
                           sendDataWithBooks_,
                           key,
                           mode,
                           filenameMatching,
                           sendMetadata,
                           manualExplanation,
                           lastSync,
                           schedule,
                           system,
                           !setup_.pending && system == "crosspoint" && !key.isEmpty()
                                           && server == server_ && username == username_
                                   ? annotationChoice_
                                   : AnnotationChoice::Unset,
                           type,
                           setup_.pending && !key.isEmpty(),
                           setup_.annotations,
                           setup_.metadataChosen,
                           sendKobaltSessions_,
                           sendKoboSessions_ };
    if (!accountWriter().writeNow(
                [path = accountPath_, account] { return writeAccount(path, account); })) {
        storageError_ = message("kosync.storage_error");
        return false;
    }
    if (type != ServerType::Standard || key.isEmpty() || server != server_ || username != username_)
        fallbackPending_ = false;
    server_ = server;
    username_ = username;
    key_ = key;
    serverSystem_ = system;
    serverType_ = type;
    mode_ = mode;
    manualExplanation_ = manualExplanation;
    lastSync_ = lastSync;
    syncTimeDirty_ = false;
    deviceName_ = deviceName;
    filenameMatching_ = filenameMatching;
    sendMetadata_ = sendMetadata;
    setup_.pending = account.setupPending;
    setup_.metadataChosen = !account.setupPending || account.metadataChosen;
    annotationChoice_ = account.annotationChoice;
    schedule_ = schedule;
    storageError_.clear();
    return true;
}

void Client::setDefaultDeviceName(const QString &name)
{
    defaultDeviceName_ = validDeviceName(name) && !name.trimmed().isEmpty()
            ? name.trimmed()
            : QStringLiteral("Kobalt");
}

bool Client::setDeviceName(const QString &name)
{
    if (!validDeviceName(name))
        return false;
    return save(server_, username_, key_, mode_, lastSync_, name.trimmed(), filenameMatching_,
                sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_);
}

void Client::setDeviceModel(const QString &model)
{
    setDefaultDeviceName(model.isEmpty() ? QString() : model + QStringLiteral(" (Kobalt)"));
    defaultKoboDeviceName_ =
            model.isEmpty() ? QStringLiteral("Kobo") : model + QStringLiteral(" (Kobo)");
}

bool Client::setKoboDeviceName(const QString &name)
{
    if (!validDeviceName(name))
        return false;
    const auto previous = koboDeviceName_;
    koboDeviceName_ = name.trimmed();
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
             sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    koboDeviceName_ = previous;
    return false;
}

bool Client::setSendDataWithBooks(bool on)
{
    const bool previous = sendDataWithBooks_;
    sendDataWithBooks_ = on;
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
             sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    sendDataWithBooks_ = previous;
    return false;
}

void Client::findBooks(const QList<QByteArray> &documents,
                       std::function<void(QSet<QByteArray>, QString)> done)
{
    constexpr int mostHashes = 500; // BookOrbit's limit for one request
    // Without titles, BookOrbit does not list the missing ones for review.
    QJsonObject body;
    body["deviceId"] = QString(deviceId_).remove('{').remove('}');
    body["deviceModel"] = QString("Kobalt");
    body["pluginVersion"] = QString("kobalt");
    QJsonArray hashes;
    for (int i = 0; i < documents.size() && i < mostHashes; ++i)
        hashes.append(QString::fromLatin1(documents.at(i)));
    body["hashes"] = hashes;
    const auto rest = documents.mid(hashes.size());
    transport_.request(
            "POST", "/plugin/match-check", server_, username_, key_, body,
            [this, done, rest](int, QJsonObject response, QString error) {
                if (error.isEmpty() && !response.value("matches").isArray())
                    error = strings::get("upload.unexpected_answer");
                QSet<QByteArray> found;
                for (const auto &match : response.value("matches").toArray())
                    found.insert(match.toObject().value("hash").toString().toLatin1());
                if (!error.isEmpty() || rest.isEmpty())
                    return done(found, error);
                findBooks(rest, [done, found](QSet<QByteArray> more, const QString &later) {
                    done(more.unite(found), later);
                });
            },
            false);
}

QString Client::koboDeviceId() const
{
    return derivedDeviceId("kobo");
}

QString Client::derivedDeviceId(const QByteArray &purpose) const
{
    return QUuid::createUuidV5(QUuid(deviceId_), purpose).toString().remove('{').remove('}');
}

bool Client::setServerType(ServerType type)
{
    if (type == serverType_)
        return true;
    if (busy() || basicAuth())
        return false;
    transport_.cancelProbe();
    return save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
                setup_.pending && !setup_.metadataChosen ? type == ServerType::CrossPoint
                                                         : sendMetadata_,
                manualExplanation_, schedule_,
                type == ServerType::CrossPoint          ? QStringLiteral("crosspoint")
                        : type == ServerType::BookOrbit ? QStringLiteral("bookorbit")
                                                        : QString(),
                type);
}

bool Client::setFilenameMatching(bool enabled)
{
    if (busy())
        return false;
    if (enabled == filenameMatching_)
        return true;
    return save(server_, username_, key_, mode_, {}, deviceName_, enabled, sendMetadata_,
                manualExplanation_, schedule_, serverSystem_, serverType_);
}

bool Client::setSendMetadata(bool enabled)
{
    if (enabled == sendMetadata_)
        return true;
    const bool previous = setup_.metadataChosen;
    setup_.metadataChosen = true;
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_, enabled,
             manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    setup_.metadataChosen = previous;
    return false;
}

bool Client::setMode(Mode mode)
{
    return save(server_, username_, key_, mode, lastSync_, deviceName_, filenameMatching_,
                sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_);
}

bool Client::setSchedule(const Schedule &schedule)
{
    if (!validScheduleMinutes(schedule.minutes))
        return false;
    return save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
                sendMetadata_, manualExplanation_, schedule, serverSystem_, serverType_);
}

bool Client::setManualExplanation(bool enabled)
{
    return save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
                sendMetadata_, enabled, schedule_, serverSystem_, serverType_);
}

bool Client::setSendSessions(bool kobalt, bool kobo)
{
    if (kobalt == sendKobaltSessions_ && kobo == sendKoboSessions_)
        return true;
    const bool previousKobalt = sendKobaltSessions_, previousKobo = sendKoboSessions_;
    sendKobaltSessions_ = kobalt;
    sendKoboSessions_ = kobo;
    if (!save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
              sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_)) {
        sendKobaltSessions_ = previousKobalt;
        sendKoboSessions_ = previousKobo;
        return false;
    }
    const auto file = outbox::path(accountPath_);
    if (!kobalt)
        outbox::forget(file, false);
    if (!kobo)
        outbox::forget(file, true);
    return true;
}

bool Client::uploadSessions(const SessionBook &book, std::function<void()> done)
{
    const auto file = outbox::path(accountPath_);
    if (!signedIn() || !bookOrbit() || (!sendKobaltSessions_ && !sendKoboSessions_)
        || book.document.size() != 32 || !outbox::enable(file, server() + '\n' + username_))
        return false;
    // The history and Kobo's database are read on the profile writer, after
    // any save of the open session.
    if (!sessions_)
        sessions_ = new ActivityRecordStore(QFileInfo(accountPath_).path(), this);
    sessions_->nickelDatabase =
            sendKoboSessions_ ? QStringLiteral("/mnt/onboard/.kobo/KoboReader.sqlite") : QString();

    struct Found
    {
        std::shared_ptr<QVector<outbox::Session>> sessions =
                std::make_shared<QVector<outbox::Session>>();
        // Sessions whose place is not known yet, and their two positions each.
        QVector<int> unplaced;
        QStringList positions;
    };

    const auto found = std::make_shared<Found>();
    const auto scan = ++sessionScan_;
    sessionsFailed_ = false;
    koboNamed_ = false;
    sessions_->load(
            QString(), QDate::currentDate(),
            [found, book, kobalt = sendKobaltSessions_,
             directory = QFileInfo(accountPath_).path()](ActivityRecords &records) {
                const auto places = storage::places::load(directory);
                QHash<QString, bool> same;
                for (const auto &session : records.sessions) {
                    if (!session.nickel) {
                        if (!kobalt || session.identity != book.identity)
                            continue;
                    } else {
                        // Only copied books. BookOrbit's own Kobo sync reports
                        // the books it delivered, which Nickel names differently.
                        if (!session.contentId.startsWith(QLatin1String("file:///")))
                            continue;
                        if (!same.contains(session.contentId)) {
                            QFile copy(session.contentId.mid(7));
                            same.insert(session.contentId,
                                        copy.open(QIODevice::ReadOnly)
                                                && documentDigest(copy) == book.document);
                        }
                        if (!same.value(session.contentId))
                            continue;
                    }
                    outbox::Session item;
                    item.kobo = session.nickel;
                    item.startedMs = session.started;
                    item.activeMs = session.milliseconds;
                    item.observedMs = session.observed;
                    if (!session.nickel) {
                        const auto place = places.value(session.started);
                        item.from = place.from;
                        item.to = place.to;
                        if (item.from < 0 || item.to < 0) {
                            found->unplaced.append(found->sessions->size());
                            found->positions << session.startPosition << session.endPosition;
                        }
                    }
                    found->sessions->append(item);
                }
            },
            [this, found, scan, book, done](bool ok, ActivityRecords) {
                if (scan != sessionScan_)
                    return;
                if (!ok) {
                    sessionsFailed_ = true;
                    return done();
                }
                if (!book.restore)
                    return placeSessions(book, found->sessions, found->positions, found->unplaced,
                                         done);
                restored_ = 0;
                const auto lost = std::make_shared<QVector<outbox::Missing>>(
                        outbox::missing(outbox::path(accountPath_), book.document, *found->sessions,
                                        *book.restore, &restorable_));
                sendRestored(book.document, lost, done);
            },
            ActivityRecordStore::Scope::Full);
    return true;
}

void Client::placeSessions(const SessionBook &book,
                           std::shared_ptr<QVector<outbox::Session>> sessions,
                           const QStringList &positions, const QVector<int> &unplaced,
                           std::function<void()> done)
{
    if (unplaced.isEmpty() || !book.locate)
        return sendSessionBatch(book.document, sessions, done);
    auto *timeout = new QTimer(this);
    timeout->setSingleShot(true);
    const auto answered = std::make_shared<bool>(false);
    const auto finish = [this, scan = sessionScan_, document = book.document, sessions, unplaced,
                         done, answered,
                         timer = QPointer<QTimer>(timeout)](const QVector<double> &places) {
        if (*answered)
            return;
        *answered = true;
        if (timer)
            timer->deleteLater();
        if (scan != sessionScan_)
            return;
        if (places.size() == 2 * unplaced.size()) {
            QHash<qint64, storage::places::Place> learned;
            for (int i = 0; i < unplaced.size(); ++i) {
                auto &session = (*sessions)[unplaced.at(i)];
                session.from = places.at(2 * i);
                session.to = places.at(2 * i + 1);
                if (session.from >= 0 && session.to >= 0)
                    learned.insert(session.startedMs, { session.from, session.to });
            }
            storage::places::save(QFileInfo(accountPath_).path(), learned);
        } else {
            // A session is sent once, so one without its place waits for the
            // next sync.
            for (int i = unplaced.size() - 1; i >= 0; --i)
                sessions->remove(unplaced.at(i));
        }
        sendSessionBatch(document, sessions, done);
    };
    connect(timeout, &QTimer::timeout, this, [finish] { finish({}); });
    timeout->start(10000);
    book.locate(positions, finish);
}

void Client::sendSessionBatch(const QByteArray &document,
                              std::shared_ptr<const QVector<outbox::Session>> sessions,
                              std::function<void()> done)
{
    const auto file = outbox::path(accountPath_);
    QVector<outbox::Session> kobalt, kobo;
    for (const auto &session : *sessions)
        (session.kobo ? kobo : kobalt).append(session);
    auto batch = outbox::batch(file, deviceId_, document, kobalt);
    if (batch.body.isEmpty()) {
        batch = outbox::batch(file, koboDeviceId(), document, kobo);
        if (batch.body.isEmpty())
            return done();
        if (!koboNamed_) {
            koboNamed_ = true;
            return nameDevice(koboDeviceId(), koboDeviceName(), [this, document, sessions, done] {
                sendSessionBatch(document, sessions, done);
            });
        }
    }
    transport_.request(
            "POST", "/plugin/page-stats", server_, username_, key_, batch.body,
            [this, file, batch, sessions, done](int, QJsonObject response, QString error) {
                // A long history takes several requests.
                if (error.isEmpty() && outbox::acknowledge(file, batch, response)) {
                    sendSessionBatch(batch.document, sessions, done);
                } else {
                    sessionsFailed_ = true;
                    done();
                }
            },
            false);
}

void Client::nameDevice(const QString &id, const QString &name, std::function<void()> done)
{
    // A finished sweep is how BookOrbit learns a device's name without a
    // position. A server that refuses it still takes the sessions.
    QJsonObject body;
    body["deviceId"] = id;
    body["deviceModel"] = name.left(100);
    body["pluginVersion"] = QString("kobalt");
    body["booksMatched"] = 0;
    body["pageStatsUploaded"] = 0;
    body["annotationsUpserted"] = 0;
    transport_.request(
            "POST", "/plugin/sweeps", server_, username_, key_, body,
            [this, done, scan = sessionScan_](int, QJsonObject, QString) {
                if (scan == sessionScan_)
                    done();
            },
            false);
}

void Client::sendRestored(const QByteArray &document,
                          std::shared_ptr<QVector<outbox::Missing>> missing,
                          std::function<void()> done)
{
    if (missing->isEmpty())
        return done();
    // One request holds one device's sessions: one reader and one copy.
    const bool kobo = missing->first().session.kobo;
    const int restore = missing->first().restore;
    QVector<outbox::Session> group;
    for (const auto &lost : *missing)
        if (lost.session.kobo == kobo && lost.restore == restore)
            group.append(lost.session);
    const auto id = derivedDeviceId(QByteArray(kobo ? "kobo" : "kobalt") + "-restore-"
                                    + QByteArray::number(restore));
    const auto file = outbox::path(accountPath_);
    const auto batch = outbox::batch(file, id, document, group, restore);
    if (batch.body.isEmpty()) {
        sessionsFailed_ = true;
        return done();
    }
    nameDevice(
            id, kobo ? koboDeviceName() : deviceName(), [this, file, batch, missing, done, kobo] {
                transport_.request(
                        "POST", "/plugin/page-stats", server_, username_, key_, batch.body,
                        [this, file, batch, missing, done, kobo](int, QJsonObject response,
                                                                 QString error) {
                            if (!error.isEmpty() || !outbox::acknowledge(file, batch, response)) {
                                sessionsFailed_ = true;
                                return done();
                            }
                            for (const auto &part : batch.parts) {
                                for (int i = missing->size() - 1; i >= 0; --i) {
                                    const auto &session = missing->at(i).session;
                                    if (session.kobo == kobo
                                        && QString::number(session.startedMs / 1000) == part.key) {
                                        missing->remove(i);
                                        ++restored_;
                                    }
                                }
                            }
                            sendRestored(batch.document, missing, done);
                        },
                        false);
            });
}

void Client::syncStoredBook(const StoredBook &book, std::function<void(QString)> done)
{
    SessionBook sessions;
    sessions.document = book.document;
    sessions.identity = book.identity;
    sessions.restore = book.restore;
    restorable_ = restored_ = 0;
    const auto then = [this, book, done] {
        if (sessionsFailed_)
            return done(strings::get("upload.sessions_failed"));
        if (book.restore)
            return done({});
        pushStoredPosition(book, done);
    };
    sessionsFailed_ = false;
    if (book.resend)
        outbox::resend(outbox::path(accountPath_), book.document);
    if (!uploadSessions(sessions, then))
        then();
}

void Client::pushStoredPosition(const StoredBook &book, std::function<void(QString)> done)
{
    struct Saved
    {
        Progress progress;
        qint64 readMs = 0;
    };

    const auto saved = std::make_shared<Saved>();
    if (!sessions_)
        sessions_ = new ActivityRecordStore(QFileInfo(accountPath_).path(), this);
    sessions_->load(
            QString(), QDate::currentDate(),
            [saved, paths = book.paths, identity = book.identity](ActivityRecords &records) {
                const auto state = storage::readBookState(paths, identity).object;
                if (state.value("book").toString() != identity)
                    return;
                saved->progress.position = state.value("position").toString();
                saved->progress.percentage = state.contains("book_fraction")
                        ? state.value("book_fraction").toDouble()
                        : state.value("percent").toDouble() / 100;
                // When this position was reached.
                for (const auto &session : records.sessions) {
                    if (!session.nickel && session.identity == identity)
                        saved->readMs = qMax(saved->readMs, session.started + session.observed);
                }
            },
            [this, saved, book, done](bool ok, ActivityRecords) {
                if (!ok)
                    return done(strings::get("upload.sessions_failed"));
                // The device's reader may have moved on since Kobalt saved.
                if (saved->progress.position.isEmpty() || !saved->readMs
                    || (book.native && book.openedMs > saved->readMs + 10 * 60 * 1000))
                    return done({});
                pull(
                        book.progressDocument,
                        [this, saved, book, done](const Progress &remote, const QString &error) {
                            if (!error.isEmpty())
                                return done(error);
                            if (remote.found && remote.timestamp * 1000 >= saved->readMs)
                                return done({});
                            push(book.progressDocument, saved->progress, book.metadata, done);
                        },
                        false);
            },
            ActivityRecordStore::Scope::Full);
}

void Client::findBook(const QByteArray &document, const QString &title, const QString &author,
                      std::function<void(bool, int, QString)> done)
{
    // BookOrbit lists a book it lacks for review, so it gets the name too.
    QJsonObject book;
    book["hash"] = QString::fromLatin1(document);
    book["title"] = title.left(500);
    book["authors"] = author.left(1000);
    book["source"] = QString("file");
    QJsonObject body;
    body["deviceId"] = QString(deviceId_).remove('{').remove('}');
    body["deviceModel"] = QString("Kobalt");
    body["pluginVersion"] = QString("kobalt");
    // Qt 5.2 has no initializer list for arrays.
    QJsonArray hashes, books;
    hashes.append(QString::fromLatin1(document));
    books.append(book);
    body["hashes"] = hashes;
    body["books"] = books;
    transport_.request(
            "POST", "/plugin/match-check", server_, username_, key_, body,
            [done](int, QJsonObject response, QString error) {
                if (error.isEmpty() && !response.value("matches").isArray())
                    error = strings::get("upload.unexpected_answer");
                const auto matches = response.value("matches").toArray();
                done(!matches.isEmpty(), matches.at(0).toObject().value("bookId").toInt(), error);
            },
            false);
}

bool Client::logout()
{
    cancel();
    return save(server_, username_, {}, Mode::Manual, lastSync_, deviceName_, filenameMatching_,
                sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_);
}

bool Client::recordSyncSuccess()
{
    if (!signedIn() || !writable_)
        return false;
    lastSync_ = QDateTime::currentDateTimeUtc();
    syncTimeDirty_ = true;
    return true;
}

std::function<bool()> Client::syncTimeWrite() const
{
    return [path = accountPath_, server = server_, username = username_, key = key_,
            device = deviceId_, stamp = lastSync_, filenameMatching = filenameMatching_] {
        const auto read = storage::readJsonFile(path);
        if (read.status != storage::ReadStatus::Ok)
            return false;
        auto object = read.object;
        // Another client may have changed or removed the account. Never
        // restore old credentials or overwrite its settings just for a date.
        if (object.value("schema").toDouble() != accountSchema(key)
            || savedServerText(object) != server.toString(QUrl::EncodeSpaces)
            || object.value("username").toString() != username
            || object.value("key").toString().toLatin1() != key
            || object.value("device_id").toString() != device
            || object.value("match_method").toString("binary")
                    != (filenameMatching ? "filename" : "binary"))
            return false;
        const auto existing =
                QDateTime::fromString(object.value("last_sync").toString(), Qt::ISODate);
        if (existing.isValid() && existing >= stamp)
            return true;
        object["server"] = server.toString(QUrl::EncodeSpaces);
        object["last_sync"] = stamp.toUTC().toString(Qt::ISODate);
        return writeAccountFile(path, object);
    };
}

bool Client::persistSyncTime()
{
    if (!syncTimeDirty_)
        return true;
    const bool saved = accountWriter().writeNow(syncTimeWrite());
    if (saved)
        syncTimeDirty_ = false;
    else
        diagnostic("kosync-sync-time-unsaved", {}, DiagnosticSeverity::Warning);
    return saved;
}

void Client::queueSyncTime()
{
    if (!syncTimeDirty_)
        return;
    accountWriter().post(syncTimeWrite(), [](bool saved) {
        if (!saved)
            diagnostic("kosync-sync-time-unsaved", {}, DiagnosticSeverity::Warning);
    });
}

bool Client::accountWritesPending()
{
    return !accountWriter().idle();
}

bool Client::releaseAccountWrites()
{
    return accountWriter().discardPending();
}

QString loginError(const QString &server, const QString &username, const QString &password)
{
    if (serverUrl(server).isEmpty())
        return message("kosync.invalid_server");
    if (username.trimmed().isEmpty() || username.contains('\r') || username.contains('\n')
        || username.contains(QChar::Null) || username.size() > 256)
        return message("kosync.invalid_username");
    if (password.isEmpty())
        return message("kosync.missing_password");
    return {};
}

void Client::login(const QString &server, const QString &username, const QString &password,
                   Done done, ServerDetected detected, ServerType type, Login login)
{
    const auto error = loginError(server, username, password);
    if (!error.isEmpty()) {
        done(error);
        return;
    }
    if (busy()) {
        done(message("kosync.busy"));
        return;
    }
    transport_.cancelProbe();
    const auto url = serverUrl(server);
    const bool orbit = type == ServerType::BookOrbit;
    if ((type != ServerType::Automatic && !orbit) || officialServer(url) || !detected) {
        const auto system = type == ServerType::CrossPoint ? QStringLiteral("crosspoint")
                : orbit                                    ? QStringLiteral("bookorbit")
                : type == ServerType::Automatic && officialServer(url) ? QStringLiteral("koreader")
                                                                       : QString();
        if (detected)
            detected(systemLabel(system));
        loginAt(url, system, username, password, std::move(done), type, false, login);
        return;
    }

    transport_.discoverServer(url,
                              [this, username, password, done, detected, login, orbit,
                               type](const QUrl &resolved, const QString &found) {
                                  const auto system = orbit ? QStringLiteral("bookorbit") : found;
                                  detected(systemLabel(system));
                                  loginAt(resolved, system, username, password, done, type,
                                          system.isEmpty(), login);
                              });
}

bool Client::detectSavedServer(ServerDetected detected, std::function<void()> finished)
{
    if (!signedIn() || !writable_ || serverType_ != ServerType::Automatic || officialServer(server_)
        || !serverSystem_.isEmpty())
        return false;
    return transport_.discoverSavedServer(server_, username_, key_,
                                          [this, detected, finished](const QString &system) {
                                              if (!system.isEmpty()) {
                                                  serverSystem_ = system;
                                                  if (setup_.pending && !setup_.metadataChosen)
                                                      sendMetadata_ = canSyncAnnotations();
                                                  queueServerSystem();
                                                  if (detected)
                                                      detected(serverSystemLabel());
                                              }
                                              if (finished)
                                                  finished();
                                          });
}

void Client::annotationRequestFailed()
{
    if (serverType_ != ServerType::CrossPoint || !syncAnnotations())
        return;
    // Progress already used the same account. Keep its credentials and
    // schedule, and defer the warning if the reader is going to sleep.
    serverType_ = ServerType::Standard;
    serverSystem_.clear();
    annotationChoice_ = AnnotationChoice::Unset;
    fallbackPending_ = true;
    if (writable_)
        queueServerSystem();
}

void Client::acknowledgeFallback()
{
    if (!fallbackPending_)
        return;
    fallbackPending_ = false;
    if (writable_)
        queueServerSystem();
}

void Client::queueServerSystem()
{
    // Preserve concurrent preference saves. Discovery must never change credentials.
    accountWriter().tryPost([path = accountPath_, server = server_, username = username_,
                             key = key_, device = deviceId_, system = serverSystem_,
                             type = serverType_, warning = fallbackPending_,
                             offered = annotationChoice_ == AnnotationChoice::Off] {
        const auto read = storage::readJsonFile(path);
        auto object = read.object;
        const auto savedServer = serverUrl(savedServerText(object));
        if (read.status != storage::ReadStatus::Ok || savedServer != server
            || !validAccount(object, savedServer, key)
            || object.value("username").toString() != username
            || object.value("key").toString().toLatin1() != key
            || object.value("device_id").toString() != device)
            return true;
        const auto savedType = object.value("server_type").toString();
        if (type == ServerType::Standard) {
            if (warning && savedType == "crosspoint") {
                object["server_type"] = QStringLiteral("kosync");
                object.remove("server_system");
                object.remove("crosspoint_sync_v2");
                object["crosspoint_fallback"] = true;
            } else if (!warning && savedType == "kosync") {
                object.remove("crosspoint_fallback");
            } else {
                return true;
            }
            return writeAccountFile(path, object);
        }
        if (savedType == "kosync")
            return true;
        const auto saved = object.value("server_system").toString();
        if (!saved.isEmpty() && (saved != system || !offered))
            return true;
        object["server_system"] = system;
        if (offered && !object.value("crosspoint_sync_v2").isBool())
            object["crosspoint_sync_v2"] = false;
        return writeAccountFile(path, object);
    });
}

void Client::loginAt(const QUrl &url, const QString &system, const QString &username,
                     const QString &password, Done done, ServerType type, bool probe, Login login)
{
    QByteArray key;
    if (basicSystem(system)) {
        if (url.scheme() != "https") {
            done(message("kosync.basic_https_required"));
            return;
        }
        key = "Basic " + (username.toUtf8() + ':' + password.toUtf8()).toBase64();
        if (!validBasicKey(url, username, key)) {
            done(message("kosync.basic_invalid_credentials"));
            return;
        }
    } else {
        key = QCryptographicHash::hash(password.toUtf8(), QCryptographicHash::Md5).toHex();
    }
    transport_.request("GET", "/users/auth", url, username, key, {},
                       [this, url, system, username, key, done, type, probe,
                        login](int status, QJsonObject object, QString error) {
                           // KOReader accepts HTTP 200 here. Grimmory names the user
                           // instead of returning the reference server's authorized field.
                           const auto user = object.value("username");
                           const bool authorized = object.contains("authorized")
                                   ? object.value("authorized").toString() == "OK"
                                           && (user.isUndefined() || user.toString() == username)
                                   : object.size() == 1 && user.toString() == username;
                           if (error.isEmpty() && (status != 200 || !authorized))
                               error = detail::failure("kosync.invalid_response", "sign-in",
                                                       qt::object({ { "stage", "authorization" },
                                                                    { "http_status", status } }));
                           if (!error.isEmpty())
                               return done(error);
                           const auto finish = [this, url, username, key, type, done,
                                                login](const QString &product) {
                               const auto previous = setup_;
                               const bool same = url == server_ && username == username_;
                               setup_ = {};
                               setup_.pending = login == Login::ReviewSettings;
                               if (same) {
                                   setup_.metadataChosen = previous.metadataChosen;
                                   setup_.annotations = previous.pending
                                           ? previous.annotations
                                           : annotationChoice_ != AnnotationChoice::Off;
                               }
                               const bool metadata = setup_.pending && !setup_.metadataChosen
                                       ? product == "crosspoint"
                                       : sendMetadata_;
                               const bool saved =
                                       save(url, username, key, Mode::Automatic,
                                            same ? lastSync_ : QDateTime{}, deviceName_,
                                            filenameMatching_, metadata, manualExplanation_,
                                            schedule_, product, type);
                               if (!saved)
                                   setup_ = previous;
                               done(saved ? QString() : message("kosync.storage_error"));
                           };
                           if (probe)
                               transport_.probeCrosspoint(url, username, key, finish);
                           else
                               finish(system);
                       });
}

bool Client::setSetupAnnotations(bool enabled)
{
    if (!setup_.pending || !canSyncAnnotations())
        return false;
    const bool previous = setup_.annotations;
    setup_.annotations = enabled;
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
             sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    setup_.annotations = previous;
    return false;
}

bool Client::finishSetup(bool annotations)
{
    if (!setup_.pending || (annotations && !canSyncAnnotations()))
        return false;
    const auto previous = annotationChoice_;
    setup_.pending = false;
    annotationChoice_ = annotations ? AnnotationChoice::On : AnnotationChoice::Off;
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
             sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    annotationChoice_ = previous;
    setup_.pending = true;
    return false;
}

void Client::annotationOfferShown()
{
    if (!needsAnnotationOffer())
        return;
    annotationChoice_ = AnnotationChoice::Off;
    if (writable_)
        queueServerSystem();
}

bool Client::setSyncAnnotations(bool enabled)
{
    if (!canSyncAnnotations())
        return false;
    const auto choice = enabled ? AnnotationChoice::On : AnnotationChoice::Off;
    if (choice == annotationChoice_)
        return true;
    const auto previous = annotationChoice_;
    annotationChoice_ = choice;
    if (save(server_, username_, key_, mode_, lastSync_, deviceName_, filenameMatching_,
             sendMetadata_, manualExplanation_, schedule_, serverSystem_, serverType_))
        return true;
    annotationChoice_ = previous;
    return false;
}

void Client::patchNote(detail::Transport &channel, const QByteArray &doc, const QString &id,
                       const QJsonObject &body, detail::Transport::Response done)
{
    if (!syncAnnotations() || !detail::hexDigest(doc) || id == "." || id == ".." || id.isEmpty()
        || QUrl::toPercentEncoding(id) != id.toLatin1())
        return done(0, {}, strings::get("kosync.invalid_response"));
    channel.request("PATCH", "/api/v1/clippings/" + QString::fromLatin1(doc) + "/" + id, server_,
                    username_, key_, body, std::move(done), false);
}

void Client::clippings(detail::Transport &channel, const QByteArray &document, qint64 cursor,
                       const QJsonArray &uploads, detail::Transport::Response done, bool bookmarks)
{
    if (!syncAnnotations() || !detail::hexDigest(document)) {
        done(0, {}, strings::get("crosspoint.account"));
        return;
    }
    auto path = (bookmarks ? "/api/v1/bookmarks/" : "/api/v1/clippings/")
            + QString::fromLatin1(document);
    if (uploads.isEmpty())
        path += QString("?cursor=%1&limit=8").arg(cursor);
    channel.request(uploads.isEmpty() ? "GET" : "PUT", path, server_, username_, key_,
                    uploads.isEmpty() ? QJsonObject() : qt::object({ { "items", uploads } }),
                    std::move(done), false);
}

void Client::pull(const QByteArray &document, std::function<void(Progress, QString)> done,
                  bool retryTransient)
{
    if (!signedIn() || !detail::hexDigest(document)) {
        done({}, message("kosync.unavailable"));
        return;
    }
    transport_.request(
            "GET", "/syncs/progress/" + QString::fromLatin1(document), server_, username_, key_, {},
            [done](int, QJsonObject object, QString error) {
                Progress progress;
                if (error.isEmpty() && !parseProgress(object, &progress)) {
                    diagnostic("kosync-response-invalid", qt::object({ { "stage", "progress" } }));
                    error = detail::failure("kosync.invalid_response", "read-position",
                                            qt::object({ { "stage", "progress" } }));
                }
                done(progress, error);
            },
            retryTransient);
}

void Client::push(const QByteArray &document, const Progress &progress, const Metadata &metadata,
                  Done done)
{
    if (!signedIn() || !detail::hexDigest(document) || !detail::validUpload(progress)) {
        done(message("kosync.unavailable"));
        return;
    }
    const auto object = detail::encodeProgress(document, progress, deviceName(), deviceId(),
                                               sendMetadata_ ? &metadata : nullptr);
    transport_.request(
            "PUT", "/syncs/progress", server_, username_, key_, object,
            [done, document](int status, QJsonObject response, QString error) {
                const bool acknowledged = detail::acknowledgesProgress(response, document);
                if (error.isEmpty() && (status != 200 || !acknowledged))
                    error = detail::failure("kosync.invalid_response", "upload-position",
                                            qt::object({ { "stage", "upload-acknowledgement" },
                                                         { "http_status", status } }));
                done(error);
            });
}
} // namespace kobalt::kosync
