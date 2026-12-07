// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "singletons/NativeMessaging.hpp"

#include "Application.hpp"
#include "common/Literals.hpp"
#include "common/Modes.hpp"
#include "common/QLogging.hpp"
#ifdef CHATTERINO_HAVE_PLUGINS
#    include "controllers/plugins/api/BetterBrowserEvent.hpp"
#    include "controllers/plugins/PluginController.hpp"
#endif
#include "debug/AssertInGuiThread.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/NativeMessagingProtocol.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "util/IpcQueue.hpp"
#include "util/PostToThread.hpp"
#include "util/XDGDirectory.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QStringBuilder>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <syncstream>
#include <thread>

#ifdef Q_OS_WIN
#    include "widgets/AttachedWindow.hpp"

#    include <Windows.h>
// clang-format off
// TlHelp32.h must follow Windows.h.
#    include <TlHelp32.h>
// clang-format on
#endif

namespace {

using namespace chatterino::nm::detail;
using namespace chatterino;
using namespace chatterino::literals;

const QString EXTENSION_ID = u"glknmaideaikkmemifbfkhnomoknepka"_s;
constexpr const size_t MESSAGE_SIZE = nm::MAX_IPC_MESSAGE_SIZE;
constexpr const size_t QUEUE_MAX_MESSAGES = nm::IPC_QUEUE_MAX_MESSAGES;
/// Consecutive receive errors after which the GUI queue is recreated.
constexpr int MAX_CONSECUTIVE_RECEIVE_ERRORS = 20;
/// How often idle attachment leases are checked for expiry.
constexpr int LEASE_EXPIRY_INTERVAL_MS = 5000;

struct Config {
#ifdef Q_OS_WIN
    QString fileName;
    QString registryKey;
#else
    QString browserDirectory;
    QString nmDirectory;
#endif
};

const Config FIREFOX{
#ifdef Q_OS_WIN
    .fileName = u"native-messaging-manifest-firefox.json"_s,
    .registryKey =
        u"Software\\Mozilla\\NativeMessagingHosts\\com.chatterino.chatterino"_s,
#elif defined(Q_OS_MACOS)
    .browserDirectory = u"~/Library/Application Support/Mozilla"_s,
    .nmDirectory = u"NativeMessagingHosts"_s,
#else
    .browserDirectory = u"~/.mozilla"_s,
    .nmDirectory = u"native-messaging-hosts"_s,
#endif
};

const Config CHROME{
#ifdef Q_OS_WIN
    .fileName = u"native-messaging-manifest-chrome.json"_s,
    .registryKey =
        u"Software\\Google\\Chrome\\NativeMessagingHosts\\com.chatterino.chatterino"_s,
#elif defined(Q_OS_MACOS)
    .browserDirectory = u"~/Library/Application Support/Google/Chrome/"_s,
    .nmDirectory = u"NativeMessagingHosts"_s,
#else
    .browserDirectory = u"~/.config/google-chrome"_s,
    .nmDirectory = u"NativeMessagingHosts"_s,
#endif
};

const Config EDGE{
#ifdef Q_OS_WIN
    .fileName = u"native-messaging-manifest-edge.json"_s,
    .registryKey =
        u"Software\\Microsoft\\Edge\\NativeMessagingHosts\\com.chatterino.chatterino"_s,
#elif defined(Q_OS_MACOS)
    .browserDirectory = u"~/Library/Application Support/Microsoft Edge/"_s,
    .nmDirectory = u"NativeMessagingHosts"_s,
#else
    .browserDirectory = u"~/.config/microsoft-edge"_s,
    .nmDirectory = u"NativeMessagingHosts"_s,
#endif
};

#ifdef CHATTERINO_HAVE_PLUGINS
void dispatchBetterBrowserEvent(BetterBrowserEvent event)
{
    postToThread([event = std::move(event)] {
        if (auto *plugins = getApp()->getPlugins())
        {
            plugins->dispatchBetterBrowserEvent(event);
        }
    });
}
#endif

#ifdef Q_OS_WIN
bool isSupportedOverlayTarget(HWND window)
{
    if (window == nullptr || ::IsWindow(window) == 0)
    {
        return false;
    }
    DWORD processId = 0;
    if (::GetWindowThreadProcessId(window, &processId) == 0 || processId == 0)
    {
        return false;
    }
    const auto process =
        ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, processId);
    if (process == nullptr)
    {
        return false;
    }
    wchar_t path[1024]{};
    DWORD pathLength = 1024;
    const bool havePath =
        ::QueryFullProcessImageNameW(process, 0, path, &pathLength) != 0;
    ::CloseHandle(process);
    if (!havePath)
    {
        return false;
    }
    const auto executable =
        QFileInfo(
            QString::fromWCharArray(path, static_cast<qsizetype>(pathLength)))
            .fileName();
    return executable.compare(u"chrome.exe", Qt::CaseInsensitive) == 0 ||
           executable.compare(u"firefox.exe", Qt::CaseInsensitive) == 0 ||
           executable.compare(u"vivaldi.exe", Qt::CaseInsensitive) == 0 ||
           executable.compare(u"opera.exe", Qt::CaseInsensitive) == 0 ||
           executable.compare(u"msedge.exe", Qt::CaseInsensitive) == 0 ||
           executable.compare(u"brave.exe", Qt::CaseInsensitive) == 0;
}

bool isProcessAlive(DWORD processId)
{
    if (processId == 0)
    {
        return false;
    }
    auto process =
        ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr)
    {
        return false;
    }
    DWORD exitCode = 0;
    const bool alive =
        ::GetExitCodeProcess(process, &exitCode) != 0 &&
        exitCode == STILL_ACTIVE;
    ::CloseHandle(process);
    return alive;
}

bool hasRunningSiblingHostProcess()
{
    const DWORD selfPid = ::GetCurrentProcessId();
    const QString selfPath =
        QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
    if (selfPath.isEmpty())
    {
        return false;
    }

    auto snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    bool found = false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (::Process32FirstW(snapshot, &entry) != 0)
    {
        do
        {
            if (entry.th32ProcessID == 0 || entry.th32ProcessID == selfPid)
            {
                continue;
            }
            auto process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                         FALSE, entry.th32ProcessID);
            if (process == nullptr)
            {
                continue;
            }
            wchar_t path[1024]{};
            DWORD pathLength = 1024;
            const bool havePath =
                ::QueryFullProcessImageNameW(process, 0, path, &pathLength) !=
                0;
            ::CloseHandle(process);
            if (!havePath)
            {
                continue;
            }
            const QString otherPath = QDir::toNativeSeparators(
                QString::fromWCharArray(path, static_cast<qsizetype>(pathLength)));
            if (otherPath.compare(selfPath, Qt::CaseInsensitive) == 0)
            {
                found = true;
                break;
            }
        } while (::Process32NextW(snapshot, &entry) != 0);
    }
    ::CloseHandle(snapshot);
    return found;
}
#endif

void registerNmManifest([[maybe_unused]] const Paths &paths,
                        const Config &config, const QJsonDocument &document)
{
#ifdef Q_OS_WIN
    std::ignore =
        writeManifestTo(paths.miscDirectory, u"."_s, config.fileName, document);

    const QString manifestPath = QDir::toNativeSeparators(
        QDir(paths.miscDirectory).filePath(config.fileName));
    std::ignore = writeRegistryDefaultString(config.registryKey, manifestPath);
#else
    std::ignore =
        writeManifestTo(config.browserDirectory, config.nmDirectory,
                        u"com.chatterino.chatterino.json"_s, document);
#endif
}

QJsonObject buildBaseDocument()
{
    QString executablePath = QCoreApplication::applicationFilePath();
#ifdef Q_OS_WIN
    executablePath = QDir::toNativeSeparators(executablePath);
#endif
    return QJsonObject{
        {u"name"_s, "com.chatterino.chatterino"_L1},
        {u"description"_s, "Browser interaction with chatterino."_L1},
        {u"path"_s, executablePath},
        {u"type"_s, "stdio"_L1},
    };
}

bool isValidChromeExtensionId(const QString &id)
{
    static const QRegularExpression pattern(u"^[a-p]{32}$"_s,
                                            QRegularExpression::CaseInsensitiveOption);
    return pattern.match(id).hasMatch();
}

bool isValidFirefoxExtensionId(const QString &id)
{
    static const QRegularExpression emailPattern(
        u"^[a-zA-Z0-9._-]+@[a-zA-Z0-9._-]+$"_s);
    static const QRegularExpression guidPattern(
        u"^\\{[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\}$"_s);
    return emailPattern.match(id).hasMatch() ||
           guidPattern.match(id).hasMatch();
}

#ifndef Q_OS_WIN
void writeManifestToCustomPath(const QJsonDocument &manifest)
{
    auto customPath = parseCustomPath(
        getSettings()->customNativeMessagingManifestPath.getValue());
    if (!customPath.has_value())
    {
        return;
    }

    QFile file(customPath.value());
    if (!file.open(QFile::WriteOnly | QFile::Truncate))
    {
        qCWarning(chatterinoNativeMessage)
            << "Failed to open" << customPath.value();
    }
    else
    {
        file.write(manifest.toJson());
    }
}
#endif

}  // namespace

namespace chatterino::nm::detail {

Expected<void, WriteManifestError> writeManifestTo(QString directory,
                                                   const QString &nmDirectory,
                                                   const QString &filename,
                                                   const QJsonDocument &json)
{
    if (directory.startsWith('~'))
    {
        directory = QDir::homePath() % QStringView{directory}.sliced(1);
    }

    QDir dir(directory);
    if (!dir.exists(nmDirectory) && !dir.mkdir(nmDirectory))
    {
        qCWarning(chatterinoNativeMessage)
            << "Failed to create" << nmDirectory << "in" << directory;
        return makeUnexpected(WriteManifestError::FailedToCreateDirectory);
    }
    dir.cd(nmDirectory);

    QFile file(dir.filePath(filename));
    if (!file.open(QFile::WriteOnly | QFile::Truncate))
    {
        qCWarning(chatterinoNativeMessage)
            << "Failed to open" << filename << "in" << directory;
        return makeUnexpected(WriteManifestError::FailedToCreateFile);
    }
    file.write(json.toJson());

    return {};
}

QJsonDocument buildChromeManifest(const QStringList &extensionIDs)
{
    auto obj = buildBaseDocument();
    QJsonArray allowedOriginsArr = {
        u"chrome-extension://%1/"_s.arg(EXTENSION_ID),
        u"chrome-extension://bogfpdfoagkaebimmlcbgmfmanhbhhlm/"_s,
        u"chrome-extension://ihmcbbdgnogenblkicmkhbmgglcepmfp/"_s};

    for (const auto &id : extensionIDs)
    {
        const QString trimmedID = id.trimmed().toLower();
        if (!isValidChromeExtensionId(trimmedID))
        {
            continue;
        }
        const QString origin = u"chrome-extension://%1/"_s.arg(trimmedID);
        if (!allowedOriginsArr.contains(origin))
        {
            allowedOriginsArr.append(origin);
        }
    }

    obj.insert("allowed_origins", allowedOriginsArr);

    return QJsonDocument{obj};
}

QJsonDocument buildFirefoxManifest(const QStringList &extensionIDs)
{
    auto obj = buildBaseDocument();
    QJsonArray allowedExtensions = {
        "chatterino_native@chatterino.com",
        "chatterino-better-browser@trinlol.github.io",
    };

    for (const auto &id : extensionIDs)
    {
        const QString trimmedID = id.trimmed();
        if (!isValidFirefoxExtensionId(trimmedID))
        {
            continue;
        }
        if (!allowedExtensions.contains(trimmedID))
        {
            allowedExtensions.append(trimmedID);
        }
    }

    obj.insert("allowed_extensions", allowedExtensions);

    return QJsonDocument{obj};
}

#ifdef Q_OS_WIN
bool writeRegistryDefaultString(const QString &subKey, const QString &value)
{
    const auto wideSubKey = subKey.toStdWString();
    const auto wideValue = value.toStdWString();

    HKEY key = nullptr;
    const LSTATUS createStatus = ::RegCreateKeyExW(
        HKEY_CURRENT_USER, wideSubKey.c_str(), 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (createStatus != ERROR_SUCCESS)
    {
        qCWarning(chatterinoNativeMessage)
            << "Failed to create registry key HKCU\\" << subKey
            << "error:" << createStatus;
        return false;
    }

    const auto byteLength =
        static_cast<DWORD>((wideValue.size() + 1) * sizeof(wchar_t));
    const LSTATUS setStatus = ::RegSetValueExW(
        key, nullptr, 0, REG_SZ,
        reinterpret_cast<const BYTE *>(wideValue.c_str()), byteLength);
    ::RegCloseKey(key);

    if (setStatus != ERROR_SUCCESS)
    {
        qCWarning(chatterinoNativeMessage)
            << "Failed to set default registry value for HKCU\\" << subKey
            << "error:" << setStatus;
        return false;
    }

    return true;
}
#else
std::optional<QString> parseCustomPath(QString path)
{
    if (path.isEmpty())
    {
        return {};
    }

#    ifdef Q_OS_LINUX
    path = path.replace("$XDG_CONFIG_HOME",
                        getXDGUserDirectories(XDGDirectoryType::Config).at(0))
               .replace("$XDG_DATA_HOME",
                        getXDGUserDirectories(XDGDirectoryType::Data).at(0));
#    endif

    if (path.startsWith('~'))
    {
        path = QDir::homePath() % QStringView{path}.sliced(1);
    }

    if (!path.startsWith('/'))
    {
        return {};
    }

    return path;
}
#endif

}  // namespace chatterino::nm::detail

namespace chatterino {

using namespace chatterino::nm::detail;
using namespace literals;

void registerNmHost(const Modes &modes, const Paths &paths)
{
    if (modes.isPortable)
    {
        return;
    }

    QStringList extensionIDs =
        getSettings()->additionalExtensionIDs.getValue().split(
            ';', Qt::SkipEmptyParts);

    QJsonDocument chromeManifest = buildChromeManifest(extensionIDs);
    QJsonDocument firefoxManifest = buildFirefoxManifest(extensionIDs);

    registerNmManifest(paths, CHROME, chromeManifest);
    registerNmManifest(paths, EDGE, chromeManifest);
    registerNmManifest(paths, FIREFOX, firefoxManifest);

#ifndef Q_OS_WIN
    switch (getSettings()->customNativeMessagingManifestFormat.getEnum())
    {
        case BrowserManifestFormat::Chrome:
            writeManifestToCustomPath(chromeManifest);
            break;
        case BrowserManifestFormat::Firefox:
            writeManifestToCustomPath(firefoxManifest);
            break;
    }
#endif
}

std::string &getNmQueueName(const Paths &paths)
{
    static std::string name =
        "chatterino_gui" + paths.applicationFilePathHash.toStdString();
    return name;
}

const char *BROWSER_IPC_QUEUE_NAME = "chatterino_browser";

NativeMessagingServer *NativeMessagingServer::instance_ = nullptr;

namespace {

qint64 currentUtcMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

qint64 leaseExpiry(const QJsonObject &root)
{
    const auto explicitExpiry =
        root["leaseExpiresAt"_L1].toVariant().toLongLong();
    if (explicitExpiry > 0)
    {
        return explicitExpiry;
    }
    const auto duration = root["leaseDurationMs"_L1].toVariant().toLongLong();
    const auto legacyDuration =
        duration > 0 ? duration : root["leaseMs"_L1].toVariant().toLongLong();
    return legacyDuration > 0 ? currentUtcMs() + legacyDuration : 0;
}

bool isValidHostQueueName(const QString &name)
{
    static const QRegularExpression pattern(
        u"^chatterino_browser(?:_[0-9]{1,20})?$"_s);
    return pattern.match(name).hasMatch();
}

QString parseHostQueue(const QJsonObject &root)
{
    const QString candidate = root["hostQueue"_L1].toString();
    return isValidHostQueueName(candidate) ? candidate : QString{};
}

QString desktopReadyMarkerPath()
{
    const QString dir = ipc::ipcDirectory();
    if (dir.isEmpty())
    {
        return {};
    }
    return QDir(dir).filePath(u"chatterino_gui_ready"_s);
}

void writeDesktopReadyMarker(const QString &instanceId)
{
    const QString path = desktopReadyMarkerPath();
    if (path.isEmpty() || instanceId.isEmpty())
    {
        return;
    }
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        file.write(instanceId.toUtf8());
        file.flush();
    }
}

void removeDesktopReadyMarker(const QString &expectedInstanceId)
{
    const QString path = desktopReadyMarkerPath();
    if (path.isEmpty())
    {
        return;
    }
    if (!expectedInstanceId.isEmpty())
    {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly))
        {
            const QString current = QString::fromUtf8(file.read(128)).trimmed();
            if (!current.isEmpty() && current != expectedInstanceId)
            {
                return;
            }
        }
    }
    QFile::remove(path);
}

std::vector<std::string> discoverLiveBrowserQueues()
{
    std::vector<std::string> queues;
    const QString dirPath = ipc::ipcDirectory();
    if (dirPath.isEmpty())
    {
        return queues;
    }

    QDir dir(dirPath);
    const QStringList entries = dir.entryList(
        {u"chatterino_browser"_s, u"chatterino_browser_*"_s}, QDir::Files);
    for (const QString &entry : entries)
    {
        if (!isValidHostQueueName(entry))
        {
            continue;
        }
        if (entry.startsWith(u"chatterino_browser_"_s))
        {
            bool ok = false;
            const auto pid = entry.mid(19).toULongLong(&ok);
            if (!ok || pid == 0)
            {
                continue;
            }
#ifdef Q_OS_WIN
            if (!isProcessAlive(static_cast<DWORD>(pid)))
            {
                ipc::IpcQueue::remove(entry.toStdString().c_str());
                continue;
            }
#endif
        }
        queues.push_back(entry.toStdString());
    }
    return queues;
}

bool sameIdentity(const AttachmentSession &left, const AttachmentSession &right)
{
    return left.sessionId == right.sessionId &&
           left.browserWindowId == right.browserWindowId &&
           left.tabId == right.tabId && left.generation == right.generation &&
           left.channel.compare(right.channel, Qt::CaseInsensitive) == 0 &&
           left.browserHwnd == right.browserHwnd;
}

}  // namespace

AttachmentSessionRegistry::PrepareResult AttachmentSessionRegistry::prepare(
    const AttachmentSession &candidate,
    std::optional<AttachmentSession> *replaced)
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(candidate.sessionId);
    if (it != this->sessions_.end())
    {
        if (candidate.generation < it->generation)
        {
            return PrepareResult::Stale;
        }
        if (candidate.generation == it->generation)
        {
            if (!sameIdentity(*it, candidate))
            {
                return PrepareResult::Conflict;
            }
            it->leaseExpiresAt =
                std::max(it->leaseExpiresAt, candidate.leaseExpiresAt);
            if (!candidate.hostQueue.isEmpty())
            {
                it->hostQueue = candidate.hostQueue;
            }
            return PrepareResult::AlreadyCurrent;
        }
        if (replaced != nullptr)
        {
            *replaced = *it;
        }
    }

    // One browser window can host at most one active overlay at a time. Evict
    // any stale session still registered for the same browserWindowId so a
    // tab switch between Twitch channels never leaves an earlier tab's session
    // lingering in the registry.
    if (!candidate.browserWindowId.isEmpty())
    {
        for (auto other = this->sessions_.begin();
             other != this->sessions_.end();)
        {
            if (other.key() != candidate.sessionId &&
                other->browserWindowId == candidate.browserWindowId)
            {
                if (replaced != nullptr && !replaced->has_value())
                {
                    *replaced = *other;
                }
                other = this->sessions_.erase(other);
            }
            else
            {
                ++other;
            }
        }
    }

    this->sessions_.insert(candidate.sessionId, candidate);
    return PrepareResult::Prepared;
}

AttachmentSessionRegistry::PrepareResult AttachmentSessionRegistry::renewLease(
    const AttachmentSession &candidate)
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(candidate.sessionId);
    if (it == this->sessions_.end() || candidate.generation > it->generation)
    {
        return PrepareResult::Conflict;
    }
    if (candidate.generation < it->generation)
    {
        return PrepareResult::Stale;
    }
    if (it->browserWindowId != candidate.browserWindowId ||
        it->tabId != candidate.tabId ||
        it->channel.compare(candidate.channel, Qt::CaseInsensitive) != 0)
    {
        return PrepareResult::Conflict;
    }
    it->leaseExpiresAt = std::max(it->leaseExpiresAt, candidate.leaseExpiresAt);
    if (!candidate.hostQueue.isEmpty())
    {
        it->hostQueue = candidate.hostQueue;
    }
    return PrepareResult::AlreadyCurrent;
}

bool AttachmentSessionRegistry::markReady(const QString &sessionId,
                                          qint64 generation)
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(sessionId);
    if (it == this->sessions_.end() || it->generation != generation)
    {
        return false;
    }
    it->ready = true;
    return true;
}

bool AttachmentSessionRegistry::remove(const QString &sessionId,
                                       qint64 generation)
{
    return this->take(sessionId, generation).has_value();
}

std::optional<AttachmentSession> AttachmentSessionRegistry::take(
    const QString &sessionId, qint64 generation)
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(sessionId);
    if (it == this->sessions_.end() || it->generation != generation)
    {
        return std::nullopt;
    }
    AttachmentSession removed = *it;
    this->sessions_.erase(it);
    return removed;
}

std::vector<AttachmentSession> AttachmentSessionRegistry::removeForWindow(
    const QString &winId)
{
    std::vector<AttachmentSession> removed;
    if (winId.isEmpty())
    {
        return removed;
    }
    QMutexLocker lock(&this->mutex_);
    for (auto it = this->sessions_.begin(); it != this->sessions_.end();)
    {
        if (it->winId == winId || it->browserWindowId == winId)
        {
            removed.emplace_back(*it);
            it = this->sessions_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    return removed;
}

bool AttachmentSessionRegistry::hasWindow(const QString &winId) const
{
    if (winId.isEmpty())
    {
        return false;
    }
    QMutexLocker lock(&this->mutex_);
    for (const auto &session : this->sessions_)
    {
        if (session.winId == winId || session.browserWindowId == winId)
        {
            return true;
        }
    }
    return false;
}

std::vector<AttachmentSession> AttachmentSessionRegistry::expire(qint64 now)
{
    std::vector<AttachmentSession> expired;
    QMutexLocker lock(&this->mutex_);
    for (auto it = this->sessions_.begin(); it != this->sessions_.end();)
    {
        if (it->leaseExpiresAt > 0 && it->leaseExpiresAt <= now)
        {
            expired.emplace_back(*it);
            it = this->sessions_.erase(it);
        }
        else
        {
            ++it;
        }
    }
    return expired;
}

std::optional<AttachmentSession>
    AttachmentSessionRegistry::uniqueReadyForChannel(
        const QString &channel) const
{
    QMutexLocker lock(&this->mutex_);
    std::optional<AttachmentSession> result;
    for (const auto &session : this->sessions_)
    {
        if (!session.ready ||
            (session.leaseExpiresAt > 0 &&
             session.leaseExpiresAt <= currentUtcMs()) ||
            session.channel.compare(channel, Qt::CaseInsensitive) != 0)
        {
            continue;
        }
        if (result)
        {
            return std::nullopt;
        }
        result = session;
    }
    return result;
}

bool AttachmentSessionRegistry::containsReady(const QString &sessionId,
                                              qint64 generation) const
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(sessionId);
    return it != this->sessions_.end() && it->generation == generation &&
           it->ready;
}

bool AttachmentSessionRegistry::matchesReadyIdentity(
    const AttachmentSession &candidate) const
{
    QMutexLocker lock(&this->mutex_);
    const auto it = this->sessions_.find(candidate.sessionId);
    return it != this->sessions_.end() && it->ready &&
           (it->leaseExpiresAt <= 0 || it->leaseExpiresAt > currentUtcMs()) &&
           it->generation == candidate.generation &&
           it->browserWindowId == candidate.browserWindowId &&
           it->tabId == candidate.tabId &&
           it->channel.compare(candidate.channel, Qt::CaseInsensitive) == 0;
}

std::optional<quintptr> AttachmentSessionRegistry::browserHwndForSessionOrWindow(
    const QString &sessionId, const QString &browserWindowId) const
{
    QMutexLocker lock(&this->mutex_);
    if (!sessionId.isEmpty())
    {
        const auto it = this->sessions_.find(sessionId);
        if (it != this->sessions_.end() && it->browserHwnd != 0)
        {
            return it->browserHwnd;
        }
    }
    if (!browserWindowId.isEmpty())
    {
        for (const auto &existing : this->sessions_)
        {
            if (existing.browserWindowId == browserWindowId &&
                existing.browserHwnd != 0)
            {
                return existing.browserHwnd;
            }
        }
    }
    return std::nullopt;
}

bool AttachmentSessionRegistry::empty() const
{
    QMutexLocker lock(&this->mutex_);
    return this->sessions_.isEmpty();
}

// CLIENT

namespace nm::client {

void sendMessage(const QByteArray &array)
{
    // The browser may legitimately send frames up to MAX_NATIVE_MESSAGE_SIZE,
    // but the GUI queue holds at most MAX_IPC_MESSAGE_SIZE per message. Say so
    // explicitly instead of reporting a bare delivery status.
    if (!nm::fitsIpcQueue(static_cast<std::uint64_t>(array.size())))
    {
        std::osyncstream(std::cerr)
            << "[BrowserExtension] dropping message for chatterino_gui: size "
            << array.size() << " exceeds IPC limit of "
            << nm::MAX_IPC_MESSAGE_SIZE << " bytes" << std::endl;
        return;
    }
    const auto status = ipc::sendMessage("chatterino_gui", array);
    if (status != ipc::DeliveryStatus::Delivered)
    {
        std::osyncstream(std::cerr) << "[BrowserExtension] failed to deliver message to "
                     "chatterino_gui; status="
                  << static_cast<int>(status) << std::endl;
    }
}

void writeToCout(const QByteArray &array)
{
    const auto *data = array.data();
    auto size = uint32_t(array.size());

    // We're writing the raw bytes to cout.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
    std::cout.write(reinterpret_cast<char *>(&size), 4);
    std::cout.write(data, size);
    std::cout.flush();
}

}  // namespace nm::client

namespace {

const char *deliveryFailureReason(ipc::DeliveryStatus status)
{
    switch (status)
    {
        case ipc::DeliveryStatus::QueueUnavailable:
            return "queue unavailable (native host not running?)";
        case ipc::DeliveryStatus::QueueFull:
            return "queue full";
        case ipc::DeliveryStatus::InvalidMessage:
            return "invalid message (empty or larger than the queue allows)";
        case ipc::DeliveryStatus::Delivered:
        case ipc::DeliveryStatus::Queued:
            break;
    }
    return "unknown";
}

/// Delivers GUI -> browser messages on a dedicated thread. A send can block
/// for up to the IPC operation timeout per attempt (plus retry delays), which
/// must never happen on the GUI thread. A single FIFO worker keeps messages
/// queued here in the order they were enqueued, across all calling threads.
/// (NativeMessagingServer::sendNativeChat sends synchronously and is not
/// ordered relative to this queue.)
class BrowserOutbox
{
public:
    /// Intentionally leaked: the worker must not be joined during static
    /// destruction. NativeMessagingServer shuts it down explicitly.
    static BrowserOutbox &instance()
    {
        static auto *outbox = new BrowserOutbox;
        return *outbox;
    }

    /// Returns false if the message was not accepted (outbox shutting down).
    bool enqueue(std::string queueName, QByteArray message)
    {
        if (queueName.empty())
        {
            queueName = BROWSER_IPC_QUEUE_NAME;
        }
        {
            std::lock_guard lock(this->mutex_);
            if (!this->accepting_)
            {
                return false;
            }
            if (this->pending_.size() >= MAX_PENDING)
            {
                qCWarning(chatterinoNativeMessage)
                    << "sendToBrowserExtension: outbound backlog full -"
                    << "dropping oldest message";
                this->pending_.pop_front();
            }
            this->pending_.push_back(
                OutboundMessage{std::move(queueName), std::move(message)});
            if (!this->worker_.joinable())
            {
                this->worker_ = std::thread([this] {
                    this->run();
                });
            }
        }
        this->cv_.notify_all();
        return true;
    }

    /// Stops accepting messages, lets the worker flush what is queued for up
    /// to DRAIN_TIMEOUT, then aborts and joins it (bounded by one in-flight
    /// IPC operation). The outbox accepts messages again afterwards, so a
    /// later server in the same process can still send.
    void shutdown()
    {
        std::unique_lock lock(this->mutex_);
        this->accepting_ = false;
        this->cv_.notify_all();
        const bool drained = this->cv_.wait_for(lock, DRAIN_TIMEOUT, [this] {
            return this->pending_.empty() && !this->busy_;
        });
        if (!drained)
        {
            qCWarning(chatterinoNativeMessage)
                << "sendToBrowserExtension: dropping" << this->pending_.size()
                << "undelivered message(s) at shutdown";
        }
        this->abort_ = true;
        this->cv_.notify_all();
        auto worker = std::move(this->worker_);
        lock.unlock();

        if (worker.joinable())
        {
            worker.join();
        }

        lock.lock();
        this->pending_.clear();
        this->busy_ = false;
        this->abort_ = false;
        this->accepting_ = true;
    }

private:
    struct OutboundMessage {
        std::string queueName;
        QByteArray payload;
    };

    static constexpr size_t MAX_PENDING = 256;
    static constexpr int MAX_ATTEMPTS = 3;
    static constexpr std::chrono::milliseconds RETRY_DELAY{50};
    static constexpr std::chrono::milliseconds DRAIN_TIMEOUT{500};

    void run()
    {
        while (true)
        {
            OutboundMessage item;
            {
                std::unique_lock lock(this->mutex_);
                this->cv_.wait(lock, [this] {
                    return this->abort_ || !this->pending_.empty() ||
                           !this->accepting_;
                });
                // Exit on abort, or once a shutdown drain has emptied the
                // queue.
                if (this->abort_ || this->pending_.empty())
                {
                    return;
                }
                item = std::move(this->pending_.front());
                this->pending_.pop_front();
                this->busy_ = true;
            }

            try
            {
                this->deliver(item);
            }
            catch (const std::exception &ex)
            {
                qCWarning(chatterinoNativeMessage)
                    << "sendToBrowserExtension: delivery threw:" << ex.what();
            }
            catch (...)
            {
                qCWarning(chatterinoNativeMessage)
                    << "sendToBrowserExtension: delivery threw";
            }

            {
                std::lock_guard lock(this->mutex_);
                this->busy_ = false;
            }
            // Wakes a draining shutdown().
            this->cv_.notify_all();
        }
    }

    void deliver(const OutboundMessage &item)
    {
        for (int attempt = 1; attempt <= MAX_ATTEMPTS; ++attempt)
        {
            const auto status =
                ipc::sendMessage(item.queueName.c_str(), item.payload);
            if (status == ipc::DeliveryStatus::Delivered)
            {
                if (attempt > 1)
                {
                    qCDebug(chatterinoNativeMessage)
                        << "sendToBrowserExtension: delivered to"
                        << QString::fromStdString(item.queueName) << "on retry"
                        << attempt;
                }
                return;
            }
            const auto *reason = deliveryFailureReason(status);
            // Retrying cannot make an invalid message valid.
            if (status == ipc::DeliveryStatus::InvalidMessage ||
                attempt == MAX_ATTEMPTS)
            {
                qCWarning(chatterinoNativeMessage)
                    << "sendToBrowserExtension: delivery to"
                    << QString::fromStdString(item.queueName) << "failed after"
                    << attempt << "attempt(s) -" << reason << "- message lost ("
                    << item.payload.size() << "bytes)";
                return;
            }
            qCDebug(chatterinoNativeMessage)
                << "sendToBrowserExtension: delivery to"
                << QString::fromStdString(item.queueName) << "failed -"
                << reason << "- retrying (" << attempt << "/" << MAX_ATTEMPTS
                << ")";

            std::unique_lock lock(this->mutex_);
            if (this->cv_.wait_for(lock, RETRY_DELAY, [this] {
                    return this->abort_;
                }))
            {
                return;
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<OutboundMessage> pending_;
    std::thread worker_;
    bool accepting_ = true;
    bool abort_ = false;
    /// The worker is delivering a message it already took off pending_.
    bool busy_ = false;
};

}  // namespace

void sendToBrowserExtension(const QJsonObject &obj, const QString &targetQueue)
{
    if (!tryGetApp())
    {
        qCWarning(chatterinoNativeMessage)
            << "sendToBrowserExtension: failed - app unavailable";
        return;
    }

    std::string queueName = BROWSER_IPC_QUEUE_NAME;
    if (isValidHostQueueName(targetQueue))
    {
        queueName = targetQueue.toStdString();
    }
    else if (auto *server = NativeMessagingServer::instance())
    {
        const QString fallback = server->defaultHostQueue();
        if (isValidHostQueueName(fallback))
        {
            queueName = fallback.toStdString();
        }
    }

    auto message = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    qCDebug(chatterinoNativeMessage)
        << "sendToBrowserExtension: queueing message for"
        << QString::fromStdString(queueName) << ":" << message;
    BrowserOutbox::instance().enqueue(std::move(queueName), std::move(message));
}

// SERVER
NativeMessagingServer::NativeMessagingServer()
    : thread(new ReceiverThread(*this))
    , guiContext_(std::make_unique<QObject>())
{
    instance_ = this;
    this->thread->setObjectName("C2NMReceiver");
}

NativeMessagingServer *NativeMessagingServer::instance()
{
    return instance_;
}

bool NativeMessagingServer::isBrowserAttached()
{
    if (!instance_)
    {
        return false;
    }
    return instance_->legacyBrowserAttached_ || !instance_->sessions_.empty();
}

bool NativeMessagingServer::hasActiveBrowserIntegration()
{
    if (!instance_)
    {
        return false;
    }
    if (isBrowserAttached())
    {
        return true;
    }
#ifdef Q_OS_WIN
    if (instance_->hasReceivedBrowserMessage_.load(std::memory_order_relaxed) &&
        hasRunningSiblingHostProcess())
    {
        return true;
    }
#endif
    return false;
}

ipc::DeliveryStatus NativeMessagingServer::sendNativeChat(
    const QString &channel, const QString &message, const QString &requestId)
{
    if (!instance_ || message.trimmed().isEmpty() || requestId.isEmpty())
    {
        return ipc::DeliveryStatus::InvalidMessage;
    }

    const auto session = instance_->sessions_.uniqueReadyForChannel(channel);
    if (!session)
    {
        // Do not guess between two valid windows with the same channel.
        return ipc::DeliveryStatus::InvalidMessage;
    }

    QJsonObject payload{{u"action"_s, u"sendNativeChat"_s},
                        {u"protocolVersion"_s, 2},
                        {u"message"_s, message},
                        {u"channel"_s, channel},
                        {u"requestId"_s, requestId},
                        {u"sessionId"_s, session->sessionId},
                        {u"browserWindowId"_s, session->browserWindowId},
                        {u"tabId"_s, session->tabId},
                        {u"generation"_s, session->generation}};
    const std::string targetQueue =
        isValidHostQueueName(session->hostQueue)
            ? session->hostQueue.toStdString()
            : std::string(BROWSER_IPC_QUEUE_NAME);
    return ipc::sendMessage(
        targetQueue.c_str(),
        QJsonDocument(payload).toJson(QJsonDocument::Compact));
}

ipc::DeliveryStatus NativeMessagingServer::sendMinuteWatchedViaBrowser(
    const QString &channel, const QString &channelId, const QString &streamId,
    const QString &userId, const QString &requestId)
{
    if (!instance_ || channel.trimmed().isEmpty() || channelId.trimmed().isEmpty() ||
        streamId.trimmed().isEmpty() || requestId.trimmed().isEmpty())
    {
        return ipc::DeliveryStatus::InvalidMessage;
    }

    const auto session = instance_->sessions_.uniqueReadyForChannel(channel);
    if (!session)
    {
        // No uniquely attached browser session for this channel
        return ipc::DeliveryStatus::QueueUnavailable;
    }

    QJsonObject payload{{u"action"_s, u"sendMinuteWatched"_s},
                        {u"protocolVersion"_s, 2},
                        {u"channel"_s, channel},
                        {u"channelId"_s, channelId},
                        {u"streamId"_s, streamId},
                        {u"userId"_s, userId},
                        {u"requestId"_s, requestId},
                        {u"sessionId"_s, session->sessionId},
                        {u"browserWindowId"_s, session->browserWindowId},
                        {u"tabId"_s, session->tabId},
                        {u"generation"_s, session->generation}};
    // The browser reports the outcome via a minuteWatchedResult message, so
    // no caller needs a synchronous status: keep the GUI thread unblocked and
    // the message ordered behind queued status reports.
    const std::string targetQueue =
        isValidHostQueueName(session->hostQueue)
            ? session->hostQueue.toStdString()
            : std::string(BROWSER_IPC_QUEUE_NAME);
    return BrowserOutbox::instance().enqueue(
               targetQueue,
               QJsonDocument(payload).toJson(QJsonDocument::Compact))
               ? ipc::DeliveryStatus::Queued
               : ipc::DeliveryStatus::QueueUnavailable;
}

QString NativeMessagingServer::defaultHostQueue() const
{
    QMutexLocker lock(&this->hostQueueMutex_);
    return this->lastHostQueue_;
}

void NativeMessagingServer::recordHostQueue(const QString &hostQueue)
{
    if (!isValidHostQueueName(hostQueue))
    {
        return;
    }
    QMutexLocker lock(&this->hostQueueMutex_);
    this->lastHostQueue_ = hostQueue;
}

NativeMessagingServer::~NativeMessagingServer()
{
    instance_ = nullptr;
    this->thread->requestInterruption();
    // Wake the receiver so it can observe the interruption request and shut
    // down without force-terminating the QThread.
    (void)ipc::sendMessage(
        "chatterino_gui",
        QByteArrayLiteral(R"({"action":"sync","twitchChannels":[]})"));
    if (!this->thread->wait(1500))
    {
        qCWarning(chatterinoNativeMessage)
            << "Native messaging receiver did not stop cooperatively";
    }
    {
        // Drops GUI jobs (and the lease timer) that still reference `this`.
        QMutexLocker lock(&this->guiContextMutex_);
        this->guiContext_.reset();
    }
    BrowserOutbox::instance().shutdown();
    removeDesktopReadyMarker(this->desktopInstanceId_);
    if (!ipc::IpcQueue::remove("chatterino_gui"))
    {
        qCWarning(chatterinoNativeMessage) << "Failed to remove message queue";
    }
}

void NativeMessagingServer::start()
{
    assertInGuiThread();

    // Leases must expire even when no browser message arrives (e.g. the
    // browser was force-killed), so check them periodically on the GUI thread
    // as well as after each received message.
    auto *leaseTimer = new QTimer(this->guiContext_.get());
    QObject::connect(leaseTimer, &QTimer::timeout, this->guiContext_.get(),
                     [this] {
                         this->expireSessions();
                     });
    leaseTimer->start(LEASE_EXPIRY_INTERVAL_MS);

    this->thread->start();
}

NativeMessagingServer::ReceiverThread::ReceiverThread(
    NativeMessagingServer &parent)
    : parent_(parent)
{
}

void NativeMessagingServer::ReceiverThread::run()
{
    // The GUI is the sole creator and drainer of this queue; hosts only write
    // to it. A previous GUI that was force-killed (or a host that died mid
    // send) can leave the file-backed queue with a permanently locked
    // emulated interprocess mutex, after which every send or receive on it
    // hangs. Replace the queue so this GUI always starts from a clean one.
    auto [messageQueue, error] = ipc::IpcQueue::tryReplaceOrCreate(
        "chatterino_gui", QUEUE_MAX_MESSAGES, MESSAGE_SIZE);

    if (!error.isEmpty() || !messageQueue)
    {
        qCDebug(chatterinoNativeMessage)
            << "Failed to create message queue:" << error;

        nmIpcError().set(error);
        return;
    }

    // One or more browser native hosts may already be running before this
    // desktop process launched (browser opened first). Write a desktop
    // readiness marker so hosts polling for desktop startup always notice us,
    // and broadcast desktop-ready directly to every live host queue.
    const auto announceReady = [this] {
        this->parent_.desktopInstanceId_ =
            QStringLiteral("%1:%2")
                .arg(QCoreApplication::applicationPid())
                .arg(currentUtcMs());
        writeDesktopReadyMarker(this->parent_.desktopInstanceId_);

        QJsonObject readyPayload{
            {u"type"_s, u"status"_s},
            {u"status"_s, u"desktop-ready"_s},
            {u"protocolVersion"_s, 2},
            {u"capabilities"_s, QJsonArray{u"sessions"_s}},
            {u"desktopInstance"_s, this->parent_.desktopInstanceId_},
        };
        const auto bytes =
            QJsonDocument(readyPayload).toJson(QJsonDocument::Compact);

        const auto liveQueues = discoverLiveBrowserQueues();
        for (const auto &queueName : liveQueues)
        {
            BrowserOutbox::instance().enqueue(queueName, bytes);
        }
    };
    announceReady();

    int consecutiveErrors = 0;
    while (!this->isInterruptionRequested())
    {
        auto received =
            messageQueue->receiveForWithStatus(std::chrono::milliseconds(250));
        if (received.status == ipc::ReceiveStatus::Timeout)
        {
            continue;
        }
        if (received.status == ipc::ReceiveStatus::Error)
        {
            // A queue that keeps failing is broken: recreate it once in a
            // while, and give up if even that fails.
            if (++consecutiveErrors < MAX_CONSECUTIVE_RECEIVE_ERRORS)
            {
                continue;
            }
            consecutiveErrors = 0;
            qCWarning(chatterinoNativeMessage)
                << "Message queue keeps failing - recreating it";
            messageQueue.reset();
            auto [replacement, replaceError] =
                ipc::IpcQueue::tryReplaceOrCreate(
                    "chatterino_gui", QUEUE_MAX_MESSAGES, MESSAGE_SIZE);
            if (!replaceError.isEmpty() || !replacement)
            {
                qCWarning(chatterinoNativeMessage)
                    << "Failed to recreate message queue:" << replaceError;
                nmIpcError().set(replaceError);
                return;
            }
            messageQueue = std::move(replacement);
            // Messages sent while the queue was broken are lost; let all
            // connected extensions replay their geometry into the new queue.
            announceReady();
            continue;
        }
        consecutiveErrors = 0;
        auto document = QJsonDocument::fromJson(received.data);

        this->handleMessage(document.object());
        this->parent_.expireSessions();
    }
}

void NativeMessagingServer::ReceiverThread::handleMessage(
    const QJsonObject &root)
{
    const QString hostQueue = parseHostQueue(root);
    if (!hostQueue.isEmpty())
    {
        this->parent_.recordHostQueue(hostQueue);
    }

    const auto message = nm::parseNativeMessage(root);
    if (!message)
    {
        qCDebug(chatterinoNativeMessage)
            << "NM rejected message:" << message.error;

        // A parse failure used to be dropped silently, which left the browser
        // waiting forever on an acknowledgement it would never receive: the
        // extension reported a healthy connection while chat never attached.
        // Report it so the failure is observable and the overlay can fail open.
        if (root["protocolVersion"_L1].toVariant().toLongLong() >= 2)
        {
            const auto identity = nm::parseAttachmentIdentity(root);
            if (!identity.sessionId.isEmpty())
            {
                AttachmentSession session;
                session.sessionId = identity.sessionId;
                session.browserWindowId = identity.browserWindowId;
                session.tabId = identity.tabId;
                session.generation = identity.generation;
                session.channel = identity.channel;
                session.winId =
                    root["winId"_L1].toString(identity.browserWindowId);
                session.hostQueue = hostQueue;
                this->parent_.reportSession(
                    session, u"attachment-rejected"_s, u"malformed-message"_s,
                    root["requestId"_L1].toString(
                        root["attachRequestId"_L1].toString()));
            }
        }
        return;
    }

    if (!this->isInterruptionRequested())
    {
        this->parent_.hasReceivedBrowserMessage_.store(
            true, std::memory_order_relaxed);
    }

    switch (message.action)
    {
        case nm::NativeAction::Select:
            this->handleSelect(root);
            return;
        case nm::NativeAction::Detach:
            this->handleDetach(root);
            return;
        case nm::NativeAction::Sync:
            this->handleSync(root);
            return;
        case nm::NativeAction::Engagement:
        case nm::NativeAction::PredictionLegacy:
            this->handleEngagement(root);
            return;
        case nm::NativeAction::Pin:
            this->handlePinnedMessage(root);
            return;
        case nm::NativeAction::RewardPending:
            this->handleRewardPending(root);
            return;
        case nm::NativeAction::RewardClear:
            this->handleRewardClear(root);
            return;
        case nm::NativeAction::LeaseRenew:
            this->handleLeaseRenew(root);
            return;
        case nm::NativeAction::Reconcile:
            this->handleReconcile(root);
            return;
        case nm::NativeAction::NativeChatResult:
            this->handleNativeChatResult(root);
            return;
        case nm::NativeAction::MinuteWatchedResult:
            this->handleMinuteWatchedResult(root);
            return;
        case nm::NativeAction::Unknown:
            break;
    }
}

// NOLINTBEGIN(readability-convert-member-functions-to-static)
void NativeMessagingServer::ReceiverThread::handleSelect(
    const QJsonObject &root)
{
    const auto parsed = nm::parseNativeMessage(root);
    const bool v2 = parsed.protocolVersion >= 2;
    QString type = root["type"_L1].toString();
    bool attach = root["attach"_L1].toBool();
    bool attachFullscreen = root["attach_fullscreen"_L1].toBool();
    QString name = root["name"_L1].toString(root["channel"_L1].toString());
    const QString hostQueue = parseHostQueue(root);
    QString attachRequestId = root["attachRequestId"_L1].toString();
    const QString requestId = root["requestId"_L1].toString(attachRequestId);
    AttachmentSession session;
    session.hostQueue = hostQueue;
    if (v2)
    {
        const auto identity = nm::parseAttachmentIdentity(root);
        session.sessionId = identity.sessionId;
        session.browserWindowId = identity.browserWindowId;
        session.tabId = identity.tabId;
        session.generation = identity.generation;
        session.channel = identity.channel;
        session.leaseExpiresAt = leaseExpiry(root);
        session.winId = root["winId"_L1].toString(session.browserWindowId);

        std::cerr << "[STDERR] handleSelect: received select message - "
                  << "winId: " << session.winId.toStdString()
                  << ", sessionId: " << session.sessionId.toStdString()
                  << ", generation: " << session.generation
                  << ", browserWindowId: " << session.browserWindowId.toStdString()
                  << ", tabId: " << session.tabId
                  << ", channel: " << session.channel.toStdString()
                  << ", requestId: " << requestId.toStdString()
                  << ", v2Protocol: " << v2 << std::endl;

        qCDebug(chatterinoNativeMessage)
            << "handleSelect: received select message - winId:" << session.winId
            << "sessionId:" << session.sessionId
            << "generation:" << session.generation
            << "browserWindowId:" << session.browserWindowId
            << "tabId:" << session.tabId
            << "channel:" << session.channel
            << "requestId:" << requestId
            << "v2Protocol:" << v2;
    }
    else
    {
        std::cerr << "[STDERR] handleSelect: received select message (legacy) - "
                  << "winId: " << root["winId"_L1].toString().toStdString()
                  << ", channel: " << name.toStdString()
                  << ", requestId: " << requestId.toStdString() << std::endl;

        qCDebug(chatterinoNativeMessage)
            << "handleSelect: received select message (legacy) - winId:" << root["winId"_L1].toString()
            << "channel:" << name
            << "requestId:" << requestId;
    }

#ifdef USEWINSDK
    const auto sizeObject = root["size"_L1].toObject();
    AttachedWindow::GetArgs args = {
        .winId =
            root["winId"_L1].toString(v2 ? session.browserWindowId : QString()),
        .yOffset = root["yOffset"_L1].toInt(-1),
        .x = sizeObject["x"_L1].toDouble(-1.0),
        .pixelRatio = sizeObject["pixelRatio"_L1].toDouble(-1.0),
        .width = sizeObject["width"_L1].toInt(-1),
        .height = sizeObject["height"_L1].toInt(-1),
        .bottomOffset = sizeObject["bottomOffset"_L1].toDouble(0.0),
        .fullscreen = attachFullscreen,
    };
    if (v2)
    {
        args.sessionId = session.sessionId;
        args.generation = session.generation;
        args.onLoss = [](QString sessionId, qint64 generation, QString reason) {
            if (auto *server = NativeMessagingServer::instance())
            {
                server->loseSession(sessionId, generation, reason);
            }
        };
    }

    qCDebug(chatterinoNativeMessage)
        << args.x << args.pixelRatio << args.width << args.height << args.winId;

    if (args.winId.isNull())
    {
        std::cerr << "[STDERR] handleSelect: REJECTED - winId is missing" << std::endl;
        qCDebug(chatterinoNativeMessage) << "winId in select is missing";
        if (v2)
        {
            this->parent_.reportSession(session, u"attachment-rejected"_s,
                                        u"missing-winid"_s, requestId);
        }
        return;
    }

    void *browserTarget = nullptr;
    bool browserHwndOk = false;
    const auto browserHwnd =
        root["browserHwnd"_L1].toString().toULongLong(&browserHwndOk);
    if (browserHwndOk && browserHwnd != 0)
    {
        auto target =
            reinterpret_cast<HWND>(static_cast<quintptr>(browserHwnd));
        if (::IsWindow(target))
        {
            browserTarget = target;
            session.browserHwnd = browserHwnd;
            std::cerr << "[STDERR] handleSelect: browserHwnd validation SUCCESS - hwnd: "
                      << browserHwnd << std::endl;
            qCDebug(chatterinoNativeMessage)
                << "handleSelect: browserHwnd validation SUCCESS - hwnd:" << browserHwnd;
        }
        else
        {
            std::cerr << "[STDERR] handleSelect: browserHwnd validation FAILED - IsWindow returned false for hwnd: "
                      << browserHwnd << std::endl;
            qCDebug(chatterinoNativeMessage)
                << "handleSelect: browserHwnd validation FAILED - IsWindow returned false for hwnd:" << browserHwnd;
        }
    }
    else
    {
        std::cerr << "[STDERR] handleSelect: browserHwnd validation FAILED - parsing failed or zero value, browserHwndOk: "
                  << browserHwndOk << ", browserHwnd: " << browserHwnd << std::endl;
        qCDebug(chatterinoNativeMessage)
            << "handleSelect: browserHwnd validation FAILED - parsing failed or zero value, browserHwndOk:" << browserHwndOk
            << "browserHwnd:" << browserHwnd;
    }

    if (v2 && (!root["browserWindowFocused"_L1].toBool() ||
               browserTarget == nullptr))
    {
        if (const auto existingHwnd =
                this->parent_.sessions_.browserHwndForSessionOrWindow(
                    session.sessionId, session.browserWindowId);
            existingHwnd &&
            isSupportedOverlayTarget(reinterpret_cast<HWND>(*existingHwnd)))
        {
            browserTarget = reinterpret_cast<HWND>(*existingHwnd);
            session.browserHwnd = *existingHwnd;
        }
    }

    // Chromium can launch the native host with --parent-window=0. Preserve
    // Chatterino's original foreground-window attach behavior, but capture
    // and validate the HWND here before the GUI-thread handoff. Looking up the
    // foreground window later can bind the overlay to whichever application
    // the user focused in the meantime, which also breaks move/resize tracking.
    if ((attach || attachFullscreen) && browserTarget == nullptr)
    {
        auto foreground = ::GetForegroundWindow();
        const bool foregroundWasReportedByBrowser =
            !v2 || root["browserWindowFocused"_L1].toBool();
        if (foregroundWasReportedByBrowser && foreground != nullptr)
        {
            if (isSupportedOverlayTarget(foreground))
            {
                browserTarget = foreground;
                session.browserHwnd = reinterpret_cast<quintptr>(foreground);
            }
            else if (auto rootOwner = ::GetAncestor(foreground, GA_ROOTOWNER);
                     rootOwner != nullptr && rootOwner != foreground &&
                     isSupportedOverlayTarget(rootOwner))
            {
                browserTarget = rootOwner;
                session.browserHwnd = reinterpret_cast<quintptr>(rootOwner);
            }
            else if (auto owner = ::GetWindow(foreground, GW_OWNER);
                     owner != nullptr && isSupportedOverlayTarget(owner))
            {
                browserTarget = owner;
                session.browserHwnd = reinterpret_cast<quintptr>(owner);
            }
        }
    }

#endif

    if (type != u"twitch"_s)
    {
        std::cerr << "[STDERR] handleSelect: REJECTED - unknown channel type: "
                  << type.toStdString() << std::endl;
        qCDebug(chatterinoNativeMessage) << "NM unknown channel type";
        if (v2)
        {
            this->parent_.reportSession(session, u"attachment-rejected"_s,
                                        u"unknown-channel-type"_s, requestId);
        }
        return;
    }

    if (!name.isEmpty() && !nm::isValidBrowserChannelName(name))
    {
        qCDebug(chatterinoNativeMessage) << "NM invalid channel name";
        if (v2)
        {
            this->parent_.reportSession(session, u"attachment-rejected"_s,
                                        u"invalid-channel"_s, requestId);
        }
        return;
    }

#ifdef USEWINSDK
    if ((attach || attachFullscreen) &&
        (browserTarget == nullptr ||
         !isSupportedOverlayTarget(HWND(browserTarget))))
    {
        std::cerr << "[STDERR] handleSelect: REJECTED - no validated browser target" << std::endl;
        qCDebug(chatterinoNativeMessage)
            << "handleSelect: rejecting attachment - no validated browser target";
        if (v2)
        {
            this->parent_.reportSession(session, u"attachment-rejected"_s,
                                        u"invalid-browser-hwnd"_s, requestId);
        }
        return;
    }
#elif !defined(USEWINSDK)
    if (v2 && (attach || attachFullscreen))
    {
        std::cerr << "[STDERR] handleSelect: REJECTED - unsupported platform (non-Windows)" << std::endl;
        qCDebug(chatterinoNativeMessage)
            << "handleSelect: rejecting attachment - unsupported platform (non-Windows)";
        this->parent_.reportSession(session, u"attachment-rejected"_s,
                                    u"unsupported-platform"_s, requestId);
        return;
    }
#endif

    AttachmentSessionRegistry::PrepareResult prepared =
        AttachmentSessionRegistry::PrepareResult::Prepared;
    std::optional<AttachmentSession> replaced;
    if (v2)
    {
        prepared = this->parent_.sessions_.prepare(session, &replaced);
        if (prepared == AttachmentSessionRegistry::PrepareResult::Stale ||
            prepared == AttachmentSessionRegistry::PrepareResult::Conflict)
        {
            this->parent_.reportSession(
                session, u"attachment-rejected"_s,
                prepared == AttachmentSessionRegistry::PrepareResult::Stale
                    ? u"stale-generation"_s
                    : u"session-identity-conflict"_s,
                requestId);
            return;
        }
        // The session identity stays the same when the browser resizes or
        // changes zoom/fullscreen state. Even an already-ready session must
        // apply the new geometry on the GUI thread before acknowledging this
        // select; acknowledging here leaves the overlay at its old position.
    }

    this->parent_.postToGui([=, &parent = this->parent_] {
        // Legacy peers retained a single watching-channel model. v2 overlays
        // never update it: the session owns channel routing instead.
        if (!v2 && !name.isEmpty())
        {
            auto channel = getApp()->getTwitch()->getOrAddChannel(name);
            if (getApp()->getTwitch()->getWatchingChannel().get() != channel)
            {
                getApp()->getTwitch()->setWatchingChannel(channel);
            }
        }

        if (attach || attachFullscreen)
        {
#ifdef USEWINSDK
            if (v2)
            {
                if (!parent.sessions_.markReady(session.sessionId,
                                                session.generation))
                {
                    // A detach or newer select won while the GUI job was
                    // queued; do not create or flash the stale overlay.
                    AttachedWindow::detach(args.winId, session.sessionId);
                    return;
                }
            }
            parent.legacyBrowserAttached_ = !v2;
            if (replaced && replaced->browserHwnd != session.browserHwnd)
            {
                AttachedWindow::detach(replaced->winId, replaced->sessionId);
            }
            auto *window = AttachedWindow::get(browserTarget, args);
            if (!name.isEmpty())
            {
                window->setChannel(
                    getApp()->getTwitch()->getOrAddChannel(name));
            }

            if (v2)
            {
                std::cerr << "[STDERR] handleSelect: marked session ready, calling reportSession with 'chat-attached' - "
                          << "sessionId: " << session.sessionId.toStdString()
                          << ", generation: " << session.generation << std::endl;
                qCDebug(chatterinoNativeMessage)
                    << "handleSelect: marked session ready, calling reportSession with 'chat-attached' - sessionId:"
                    << session.sessionId << "generation:" << session.generation;
                parent.reportSession(session, u"chat-attached"_s, {},
                                     requestId);
            }
            else if (!attachRequestId.isEmpty())
            {
                sendToBrowserExtension(
                    QJsonObject{
                        {u"type"_s, "status"_L1},
                        {u"status"_s, "chat-attached"_L1},
                        {u"winId"_s, args.winId},
                        {u"attachRequestId"_s, attachRequestId},
                    },
                    hostQueue);
            }
#else
            parent.legacyBrowserAttached_ = !v2;
#endif
        }
    });
}

void NativeMessagingServer::ReceiverThread::handleDetach(
    const QJsonObject &root)
{
    const auto parsed = nm::parseNativeMessage(root);
    if (parsed.protocolVersion >= 2)
    {
        const auto identity = nm::parseAttachmentIdentity(root);
        AttachmentSession session;
        session.sessionId = identity.sessionId;
        session.browserWindowId = identity.browserWindowId;
        session.tabId = identity.tabId;
        session.generation = identity.generation;
        session.channel = identity.channel;
        session.winId = root["winId"_L1].toString(identity.browserWindowId);
        session.hostQueue = parseHostQueue(root);
        const auto requestId = root["requestId"_L1].toString(
            root["attachRequestId"_L1].toString());
        if (!this->parent_.sessions_.remove(session.sessionId,
                                            session.generation))
        {
            // If no active v2 session owns this browser window (for example,
            // a legacy v1 overlay attached before v2 capability negotiation
            // finished), tear down any legacy overlay on this winId instead
            // of leaving it pinned over another tab.
            if (!this->parent_.sessions_.hasWindow(session.winId) &&
                !this->parent_.sessions_.hasWindow(session.browserWindowId) &&
                this->parent_.legacyBrowserAttached_)
            {
#ifdef USEWINSDK
                this->parent_.postToGui([session, &parent = this->parent_] {
                    parent.legacyBrowserAttached_ = false;
                    AttachedWindow::detach(session.winId);
                    parent.reportSession(session, u"detached"_s);
                });
#else
                this->parent_.legacyBrowserAttached_ = false;
                this->parent_.reportSession(session, u"detached"_s, {},
                                            requestId);
#endif
                return;
            }
            this->parent_.reportSession(session, u"attachment-rejected"_s,
                                        u"stale-generation"_s, requestId);
            return;
        }
#ifdef USEWINSDK
        this->parent_.postToGui([session, &parent = this->parent_] {
            AttachedWindow::detach(session.winId, session.sessionId);
            parent.reportSession(session, u"detached"_s);
        });
#else
        this->parent_.reportSession(session, u"detached"_s, {}, requestId);
#endif
        return;
    }

    QString winId = root["winId"_L1].toString();

    if (winId.isNull())
    {
        qCDebug(chatterinoNativeMessage) << "NM winId missing";
        return;
    }

    // Clear any v2 sessions owned by this browser window synchronously so an
    // already-queued v2 select GUI job cannot recreate the overlay after a
    // window-level detach.
    this->parent_.sessions_.removeForWindow(winId);

#ifdef USEWINSDK
    this->parent_.postToGui([winId, &parent = this->parent_] {
        qCDebug(chatterinoNativeMessage) << "NW detach";
        parent.legacyBrowserAttached_ = false;
        AttachedWindow::detach(winId);
    });
#endif
}
// NOLINTEND(readability-convert-member-functions-to-static)

void NativeMessagingServer::ReceiverThread::handleLeaseRenew(
    const QJsonObject &root)
{
    const auto identity = nm::parseAttachmentIdentity(root);
    AttachmentSession session;
    session.sessionId = identity.sessionId;
    session.browserWindowId = identity.browserWindowId;
    session.tabId = identity.tabId;
    session.generation = identity.generation;
    session.channel = identity.channel;
    session.leaseExpiresAt = leaseExpiry(root);
    session.hostQueue = parseHostQueue(root);
    const auto result = this->parent_.sessions_.renewLease(session);
    this->parent_.reportSession(
        session,
        result == AttachmentSessionRegistry::PrepareResult::Stale ||
                result == AttachmentSessionRegistry::PrepareResult::Conflict
            ? u"attachment-rejected"_s
            : u"lease-renewed"_s,
        result == AttachmentSessionRegistry::PrepareResult::Stale
            ? u"stale-generation"_s
        : result == AttachmentSessionRegistry::PrepareResult::Conflict
            ? u"session-identity-conflict"_s
            : QStringView{},
        root["requestId"_L1].toString());
}

void NativeMessagingServer::ReceiverThread::handleReconcile(
    const QJsonObject &root)
{
    // This acknowledgement is deliberately observational. The extension owns
    // desired state and will resend a select for anything it still needs.
    sendToBrowserExtension(
        QJsonObject{{u"type"_s, u"status"_s},
                    {u"protocolVersion"_s, 2},
                    {u"status"_s, u"reconcile"_s},
                    {u"requestId"_s, root["requestId"_L1].toString()}},
        parseHostQueue(root));
}

void NativeMessagingServer::ReceiverThread::handleNativeChatResult(
    const QJsonObject &root)
{
    // Result messages are acknowledgements of browser dispatch, not evidence
    // that Twitch accepted a message. Never retry an uncertain acceptance.
    const auto identity = nm::parseAttachmentIdentity(root);
    AttachmentSession candidate{
        .sessionId = identity.sessionId,
        .browserWindowId = identity.browserWindowId,
        .tabId = identity.tabId,
        .generation = identity.generation,
        .channel = identity.channel,
    };
    if (!this->parent_.sessions_.matchesReadyIdentity(candidate))
    {
        return;
    }
    const auto status = root["status"_L1].toString();
    if (status != u"accepted"_s && status != u"rejected"_s &&
        status != u"uncertain"_s)
    {
        return;
    }
    qCDebug(chatterinoNativeMessage)
        << "Native chat result" << status << root["requestId"_L1].toString()
        << identity.sessionId;
    sendToBrowserExtension(
        QJsonObject{
            {u"action"_s, u"nativeChatResult"_s},
            {u"protocolVersion"_s, 2},
            {u"status"_s, status},
            {u"requestId"_s, root["requestId"_L1].toString()},
            {u"sessionId"_s, identity.sessionId},
            {u"browserWindowId"_s, identity.browserWindowId},
            {u"tabId"_s, identity.tabId},
            {u"generation"_s, identity.generation},
            {u"reason"_s, root["reason"_L1].toString()},
        },
        parseHostQueue(root));
}

void NativeMessagingServer::ReceiverThread::handleMinuteWatchedResult(
    const QJsonObject &root)
{
    const auto channel = root["channel"_L1].toString();
    const auto status = root["status"_L1].toString();
    const auto reason = root["reason"_L1].toString(root["error"_L1].toString());
    const auto statusCode = root["statusCode"_L1].toInt();
    const auto streamId = root["streamId"_L1].toString();

    qCDebug(chatterinoNativeMessage)
        << "Minute watched result via browser:" << channel << status
        << "statusCode:" << statusCode << "reason:" << reason;
}

void NativeMessagingServer::expireSessions()
{
    // Called from the receiver thread and from the GUI-thread lease timer;
    // the registry is mutex-protected and expire() hands each session out
    // exactly once.
    for (const auto &session : this->sessions_.expire(currentUtcMs()))
    {
#ifdef USEWINSDK
        this->postToGui([session, this] {
            AttachedWindow::detach(session.winId, session.sessionId);
            this->reportSession(session, u"attachment-lost"_s,
                                u"lease-expired"_s);
        });
#else
        this->reportSession(session, u"attachment-lost"_s, u"lease-expired"_s);
#endif
    }
}

void NativeMessagingServer::ReceiverThread::handleSync(const QJsonObject &root)
{
    // Structure:
    // { action: 'sync', twitchChannels?: string[] }
    this->parent_.postToGui([&parent = this->parent_,
                             twitch = root["twitchChannels"_L1].toArray()] {
        parent.syncChannels(twitch);
    });
}

void NativeMessagingServer::reportSession(const AttachmentSession &session,
                                          QStringView status,
                                          QStringView reason,
                                          QStringView requestId)
{
    std::cerr << "[STDERR] reportSession: called with status: " << status.toString().toStdString()
              << ", sessionId: " << session.sessionId.toStdString()
              << ", generation: " << session.generation
              << ", browserWindowId: " << session.browserWindowId.toStdString()
              << ", tabId: " << session.tabId
              << ", winId: " << session.winId.toStdString()
              << ", reason: " << reason.toString().toStdString()
              << ", requestId: " << requestId.toString().toStdString() << std::endl;

    qCDebug(chatterinoNativeMessage)
        << "reportSession: called with status:" << status.toString()
        << "sessionId:" << session.sessionId
        << "generation:" << session.generation
        << "browserWindowId:" << session.browserWindowId
        << "tabId:" << session.tabId
        << "winId:" << session.winId
        << "reason:" << reason.toString()
        << "requestId:" << requestId.toString();

    QJsonObject payload{{u"type"_s, u"status"_s},
                        {u"protocolVersion"_s, 2},
                        {u"status"_s, status.toString()},
                        {u"sessionId"_s, session.sessionId},
                        {u"browserWindowId"_s, session.browserWindowId},
                        {u"tabId"_s, session.tabId},
                        {u"generation"_s, session.generation},
                        {u"winId"_s, session.winId}};
    if (session.leaseExpiresAt > 0)
    {
        payload.insert(u"leaseExpiresAt"_s, session.leaseExpiresAt);
    }
    if (!reason.isEmpty())
    {
        payload.insert(u"reason"_s, reason.toString());
    }
    if (!requestId.isEmpty())
    {
        payload.insert(u"requestId"_s, requestId.toString());
        payload.insert(u"attachRequestId"_s, requestId.toString());
    }

    const auto jsonBytes = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    std::cerr << "[STDERR] reportSession: sending JSON to browser extension: "
              << jsonBytes.toStdString() << std::endl;

    qCDebug(chatterinoNativeMessage)
        << "reportSession: sending JSON to browser extension:"
        << jsonBytes;

    sendToBrowserExtension(payload, session.hostQueue);
#ifdef CHATTERINO_HAVE_PLUGINS
    dispatchBetterBrowserEvent(BetterBrowserEvent{
        .event = u"attachment"_s,
        .sessionId = session.sessionId,
        .generation = session.generation,
        .channel = session.channel,
        .source = u"native-messaging"_s,
        .status = status.toString(),
        .reason = reason.toString(),
    });
#endif
}

void NativeMessagingServer::loseSession(const QString &sessionId,
                                        qint64 generation, QStringView reason)
{
    // The registry removal is generation-exact, so a late overlay-death event
    // cannot tear down a newer replacement session.
    const auto removed = this->sessions_.take(sessionId, generation);
    if (!removed)
    {
        return;
    }
    this->reportSession(*removed, u"attachment-lost"_s, reason);
}

void NativeMessagingServer::ReceiverThread::handleEngagement(
    const QJsonObject &root)
{
    this->parent_.postToGui([&parent = this->parent_, root] {
        parent.updateEngagement(root);
    });
}

void NativeMessagingServer::ReceiverThread::handlePinnedMessage(
    const QJsonObject &root)
{
    this->parent_.postToGui([&parent = this->parent_, root] {
        parent.updatePinnedMessage(root);
    });
}

void NativeMessagingServer::updatePinnedMessage(const QJsonObject &root)
{
    assertInGuiThread();

    QString text = root["message"_L1].toString();
    QString channelName = root["channel"_L1].toString();

    if (!channelName.isEmpty() && !nm::isValidBrowserChannelName(channelName))
    {
        return;
    }

    ChannelPtr channel;
    if (!channelName.isEmpty())
    {
        channel = getApp()->getTwitch()->getOrAddChannel(channelName);
    }
    else
    {
        channel = getApp()->getTwitch()->getWatchingChannel().get();
    }

    if (!channel || channel->isEmpty())
    {
        return;
    }

    // Pinned messages and predictions are independent now: the prediction has
    // its own banner above the chat input, so it never hijacks the pin.
    channel->setPinnedMessageText(text);
}

void NativeMessagingServer::updateEngagement(const QJsonObject &root)
{
    assertInGuiThread();

    const auto channelName = root["channel"_L1].toString();
    if (!channelName.isEmpty() && !nm::isValidBrowserChannelName(channelName))
    {
        return;
    }
    ChannelPtr channel =
        channelName.isEmpty()
            ? getApp()->getTwitch()->getWatchingChannel().get()
            : getApp()->getTwitch()->getOrAddChannel(channelName);
    if (!channel || channel->isEmpty())
    {
        return;
    }

    const auto kind = root["kind"_L1].toString().toLower() == u"poll"
                          ? EngagementKind::Poll
                          : EngagementKind::Prediction;
    const auto lifecycle =
        root["lifecycle"_L1].toString(QStringLiteral("upsert"));
    const auto status =
        root["status"_L1].toString(QStringLiteral("started")).toLower();
    // Statuses the banner cannot show ("canceled", "cancelled", "refunded"
    // from older extensions, ...) would otherwise be stored forever: they are
    // neither displayed nor auto-cleared. They mean the activity is gone.
    if (lifecycle == QStringLiteral("remove") ||
        !isDisplayableEngagementStatus(status))
    {
        // An unknown status for an activity we never stored is not a
        // removal of anything; do not report one to plugins.
        if (lifecycle != QStringLiteral("remove") &&
            !channel->getEngagement(kind).has_value())
        {
            return;
        }
        channel->clearEngagement(kind);
#ifdef CHATTERINO_HAVE_PLUGINS
        dispatchBetterBrowserEvent(BetterBrowserEvent{
            .event = u"activity"_s,
            .sessionId = root["sessionId"_L1].toString(),
            .generation = root["generation"_L1].toInteger(),
            .channel = channelName,
            .source = root["source"_L1].toString(u"browser"_s),
            .status = u"removed"_s,
            .activityKind = root["kind"_L1].toString(),
            .activityStatus = u"removed"_s,
        });
#endif
        return;
    }

    EngagementState state;
    // simplified() also folds embedded newlines, which would otherwise split
    // one banner row or system message into several.
    state.title = root["title"_L1].toString().simplified();
    if (state.title.isEmpty())
    {
        // Legacy (unversioned) peers bypass the protocol shape check.
        return;
    }
    state.status = status;
    state.winner = root["winner"_L1].toString().simplified();
    for (const auto &option : root["options"_L1].toArray())
    {
        if (state.options.size() >= nm::MAX_ENGAGEMENT_OPTIONS)
        {
            break;
        }
        const auto text = option.toString().simplified();
        if (!text.isEmpty())
        {
            state.options.append(text);
        }
    }
    const auto &previous = channel->getEngagement(kind);
    state.generation = previous && previous->generation != 0 &&
                               isSameEngagementActivity(*previous, state)
                           ? previous->generation
                           : nextEngagementGeneration();
    const auto duration = std::min(root["duration"_L1].toInt(0),
                                   nm::MAX_ENGAGEMENT_DURATION_SECONDS);
    if (state.status == QStringLiteral("started"))
    {
        const auto closesAtMs =
            nm::parseEngagementClosesAt(root["closesAt"_L1], currentUtcMs());

        if (closesAtMs > 0)
        {
            state.closesAt =
                QDateTime::fromMSecsSinceEpoch(closesAtMs, Qt::UTC);
        }
        else if (duration > 0)
        {
            state.closesAt = QDateTime::currentDateTimeUtc().addSecs(duration);
        }
        else if (previous && previous->title == state.title &&
                 previous->status == state.status)
        {
            state.closesAt = previous->closesAt;
        }
    }

    const bool transition = !previous || previous->title != state.title ||
                            previous->status != state.status ||
                            previous->winner != state.winner;
    // Keep a banner the user dismissed hidden while the same activity keeps
    // being refreshed. An ended activity followed by a started one with the
    // same title is a new activity and is shown again, as is a re-run with
    // different options.
    if (previous && previous->dismissed && previous->title == state.title &&
        previous->options == state.options &&
        (previous->status != QStringLiteral("ended") ||
         state.status == QStringLiteral("ended")))
    {
        state.dismissed = true;
    }
    channel->setEngagement(kind, state);

#ifdef CHATTERINO_HAVE_PLUGINS
    if (transition)
    {
        dispatchBetterBrowserEvent(BetterBrowserEvent{
            .event = u"activity"_s,
            .sessionId = root["sessionId"_L1].toString(),
            .generation = root["generation"_L1].toInteger(),
            .channel = channelName,
            .source = root["source"_L1].toString(u"browser"_s),
            .status = u"updated"_s,
            .activityKind = root["kind"_L1].toString(),
            .activityTitle = state.title,
            .activityStatus = state.status,
        });
    }
#endif

    if (transition)
    {
        const auto text = formatEngagement(kind, state);
        if (!text.isEmpty())
        {
            QColor highlight = kind == EngagementKind::Prediction
                                   ? QColor(0, 135, 90, 70)
                                   : QColor(26, 105, 255, 70);
            if (kind == EngagementKind::Poll &&
                state.status == QStringLiteral("locked"))
            {
                highlight = QColor(193, 125, 17, 70);
            }
            else if (state.status == QStringLiteral("ended"))
            {
                highlight = QColor(0, 158, 96, 70);
            }

            auto builder = MessageBuilder(systemMessage, text);
            builder->highlightColor = std::make_shared<QColor>(highlight);
            builder->flags.set(MessageFlag::Highlighted);
            channel->addMessage(builder.release(), MessageContext::Original);
        }
    }

    if (state.status == QStringLiteral("ended"))
    {
        const std::weak_ptr<Channel> weakChannel = channel;
        const auto generation = state.generation;
        QTimer::singleShot(30000, [weakChannel, kind, generation] {
            const auto channel = weakChannel.lock();
            if (!channel)
            {
                return;
            }
            const auto &current = channel->getEngagement(kind);
            // Only clear the activity that ended; a newer activity with the
            // same title that ended within the delay has its own timer.
            if (current && current->status == QStringLiteral("ended") &&
                current->generation == generation)
            {
                channel->clearEngagement(kind);
            }
        });
    }
}

void NativeMessagingServer::ReceiverThread::handleRewardPending(
    const QJsonObject &root)
{
    this->parent_.postToGui([&parent = this->parent_, root] {
        parent.updateRewardPending(root);
    });
}

void NativeMessagingServer::ReceiverThread::handleRewardClear(
    const QJsonObject &root)
{
    this->parent_.postToGui([&parent = this->parent_, root] {
        parent.clearRewardPending(root);
    });
}

void NativeMessagingServer::updateRewardPending(const QJsonObject &root)
{
    assertInGuiThread();

    QString channelName = root["channel"_L1].toString();
    QString rewardId = root["rewardId"_L1].toString();
    QString title = root["title"_L1].toString();
    QString prompt = root["prompt"_L1].toString();

    if (!channelName.isEmpty() && !nm::isValidBrowserChannelName(channelName))
    {
        return;
    }

    ChannelPtr channel;
    if (!channelName.isEmpty())
    {
        channel = getApp()->getTwitch()->getOrAddChannel(channelName);
    }
    else
    {
        channel = getApp()->getTwitch()->getWatchingChannel().get();
    }

    if (!channel)
    {
        return;
    }

    auto *twitchChannel = dynamic_cast<TwitchChannel *>(channel.get());
    if (!twitchChannel)
    {
        return;
    }

    twitchChannel->setPendingRewardRedemption(rewardId, title, prompt, 90);

    QString hint = title;
    if (hint.isEmpty())
    {
        hint = u"channel point reward"_s;
    }
    twitchChannel->addSystemMessage(
        QString("Send a message in chat to complete your redemption: %1")
            .arg(hint));
}

void NativeMessagingServer::clearRewardPending(const QJsonObject &root)
{
    assertInGuiThread();

    QString channelName = root["channel"_L1].toString();

    if (!channelName.isEmpty() && !nm::isValidBrowserChannelName(channelName))
    {
        return;
    }

    ChannelPtr channel;
    if (!channelName.isEmpty())
    {
        channel = getApp()->getTwitch()->getOrAddChannel(channelName);
    }
    else
    {
        channel = getApp()->getTwitch()->getWatchingChannel().get();
    }

    if (!channel)
    {
        return;
    }

    if (auto *twitchChannel = dynamic_cast<TwitchChannel *>(channel.get()))
    {
        twitchChannel->clearPendingRewardRedemption();
    }
}

void NativeMessagingServer::syncChannels(const QJsonArray &twitchChannels)
{
    assertInGuiThread();

    std::vector<ChannelPtr> updated;
    updated.reserve(twitchChannels.size());
    for (const auto value : twitchChannels)
    {
        auto name = value.toString();
        if (name.isEmpty() || !nm::isValidBrowserChannelName(name))
        {
            continue;
        }
        // the deduping is done on the extension side
        updated.emplace_back(getApp()->getTwitch()->getOrAddChannel(name));
    }

    // This will destroy channels that aren't used anymore.
    this->channelWarmer_ = std::move(updated);
}

Atomic<std::optional<QString>> &nmIpcError()
{
    static Atomic<std::optional<QString>> x;
    return x;
}

}  // namespace chatterino
