// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "util/IpcQueue.hpp"

#include "common/QLogging.hpp"
#include "singletons/Paths.hpp"

#define BOOST_INTERPROCESS_SHARED_DIR_FUNC
#include <boost/date_time/posix_time/posix_time.hpp>
#include <boost/interprocess/ipc/message_queue.hpp>
#include <QByteArray>
#include <QString>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <thread>

namespace boost_ipc = boost::interprocess;

namespace {

static const chatterino::Paths *PATHS = nullptr;

// All queue operations are deadline-bounded. The Windows implementation of
// boost::interprocess message queues emulates interprocess mutexes with
// spinning on shared memory; a process that dies while holding that mutex
// (e.g. a force-killed browser or GUI) leaves it locked forever, and the
// kernel cannot recover an emulated mutex. An unbounded send or receive on
// such a poisoned queue would spin at 100% CPU and hang the caller for the
// lifetime of the process. Every operation therefore completes (success,
// timeout, or exception) within this bound.
constexpr std::chrono::milliseconds OPERATION_TIMEOUT{250};

// A broken queue makes every receive throw immediately. Callers loop on an
// empty result, so back off before reporting the error instead of letting
// them spin at 100% CPU. Successful receives never wait for this.
constexpr std::chrono::milliseconds ERROR_BACKOFF{100};

// How often tryReplaceOrCreate retries when remove() could not delete a queue
// that a peer still holds open.
constexpr int REPLACE_ATTEMPTS = 5;

}  // namespace


namespace boost::interprocess::ipcdetail {

void get_shared_dir(std::string &shared_dir)
{
    if (!PATHS)
    {
        assert(false && "PATHS not set");
        qCCritical(chatterinoNativeMessage)
            << "PATHS not set for shared directory";
        return;
    }
    shared_dir = PATHS->ipcDirectory.toStdString();
}

#ifdef BOOST_INTERPROCESS_WINDOWS
void get_shared_dir(std::wstring &shared_dir)
{
    if (!PATHS)
    {
        assert(false && "PATHS not set");
        qCCritical(chatterinoNativeMessage)
            << "PATHS not set for shared directory";
        return;
    }
    shared_dir = PATHS->ipcDirectory.toStdWString();
}
#endif

}  // namespace boost::interprocess::ipcdetail

namespace chatterino::ipc {

void initPaths(const Paths *paths)
{
    PATHS = paths;
}

QString ipcDirectory()
{
    return PATHS ? PATHS->ipcDirectory : QString{};
}

DeliveryStatus sendMessage(const char *name, const QByteArray &data)
{
    if (data.isEmpty())
    {
        return DeliveryStatus::InvalidMessage;
    }

    try
    {
        boost_ipc::message_queue messageQueue(boost_ipc::open_only, name);

        if (data.size() >
            static_cast<qsizetype>(messageQueue.get_max_msg_size()))
        {
            return DeliveryStatus::InvalidMessage;
        }
        const auto deadline = boost::posix_time::microsec_clock::universal_time() +
                              boost::posix_time::milliseconds(
                                  OPERATION_TIMEOUT.count());
        return messageQueue.timed_send(data.data(), size_t(data.size()), 1,
                                       deadline)
                   ? DeliveryStatus::Delivered
                   : DeliveryStatus::QueueFull;
    }
    catch (boost_ipc::interprocess_exception &ex)
    {
        qCDebug(chatterinoNativeMessage)
            << "Failed to send message:" << ex.what();
        return DeliveryStatus::QueueUnavailable;
    }
}

class IpcQueuePrivate
{
public:
    IpcQueuePrivate(boost_ipc::create_only_t tag, const char *name,
                    size_t maxMessages, size_t maxMessageSize)
        : queue(tag, name, maxMessages, maxMessageSize)
    {
    }

    IpcQueuePrivate(const char *name, size_t maxMessages, size_t maxMessageSize)
        : queue(boost_ipc::open_or_create, name, maxMessages, maxMessageSize)
    {
    }

    /// Discards stale queued messages when an existing queue had to be reused.
    void drainStaleMessages(size_t maxToDrain)
    {
        const auto capacity =
            static_cast<qsizetype>(this->queue.get_max_msg_size());
        if (capacity <= 0)
        {
            return;
        }
        if (this->buffer.size() != capacity)
        {
            this->buffer.resize(capacity);
        }

        size_t drained = 0;
        while (drained < maxToDrain)
        {
            size_t messageSize = 0;
            unsigned int priority = 0;
            if (!this->queue.try_receive(this->buffer.data(),
                                         size_t(this->buffer.size()),
                                         messageSize, priority))
            {
                break;
            }
            ++drained;
        }
        if (drained > 0)
        {
            qCDebug(chatterinoNativeMessage)
                << "Drained" << drained << "stale message(s) from reused queue";
        }
    }

    /// Receives into a buffer allocated once, sized to the queue's maximum
    /// message, then copies out only the bytes that arrived. Without this,
    /// every receive would allocate a full max-size buffer.
    QByteArray receiveInto(const boost::posix_time::ptime &deadline)
    {
        const auto capacity =
            static_cast<qsizetype>(this->queue.get_max_msg_size());
        if (this->buffer.size() != capacity)
        {
            // The new storage is uninitialized
            this->buffer.resize(capacity);
        }

        size_t messageSize = 0;
        unsigned int priority = 0;
        if (!this->queue.timed_receive(this->buffer.data(),
                                       size_t(this->buffer.size()), messageSize,
                                       priority, deadline))
        {
            return {};
        }
        return {this->buffer.constData(), static_cast<qsizetype>(messageSize)};
    }

    boost_ipc::message_queue queue;
    QByteArray buffer;
};

IpcQueue::IpcQueue(IpcQueuePrivate *priv)
    : private_(priv) {};
IpcQueue::~IpcQueue() = default;

std::pair<std::unique_ptr<IpcQueue>, QString> IpcQueue::tryReplaceOrCreate(
    const char *name, size_t maxMessages, size_t maxMessageSize)
{
    try
    {
        std::unique_ptr<IpcQueuePrivate> priv;
        for (int attempt = 1; attempt <= REPLACE_ATTEMPTS; ++attempt)
        {
            boost_ipc::message_queue::remove(name);
            try
            {
                // Prefer create_only so a genuinely fresh, empty, unpoisoned
                // queue is created instead of silently reopening a full or
                // stale file-backed queue left behind by a previous process.
                priv = std::make_unique<IpcQueuePrivate>(
                    boost_ipc::create_only, name, maxMessages, maxMessageSize);
                break;
            }
            catch (const boost_ipc::interprocess_exception &)
            {
                if (attempt < REPLACE_ATTEMPTS)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
            }
        }
        if (!priv)
        {
            priv = std::make_unique<IpcQueuePrivate>(name, maxMessages,
                                                     maxMessageSize);
            try
            {
                priv->drainStaleMessages(maxMessages);
            }
            catch (const boost_ipc::interprocess_exception &ex)
            {
                qCWarning(chatterinoNativeMessage)
                    << "Could not drain reused IPC queue" << name << ":"
                    << ex.what();
            }
            if (priv->queue.get_max_msg_size() < maxMessageSize)
            {
                qCWarning(chatterinoNativeMessage)
                    << "Could not replace IPC queue" << name
                    << "- reusing existing queue with max message size"
                    << priv->queue.get_max_msg_size() << "instead of"
                    << maxMessageSize;
            }
        }
        return std::make_pair(
            std::unique_ptr<IpcQueue>(new IpcQueue(priv.release())), QString());
    }
    catch (boost_ipc::interprocess_exception &ex)
    {
        return {nullptr, QString::fromLatin1(ex.what())};
    }
}

std::pair<std::unique_ptr<IpcQueue>, QString> IpcQueue::tryOpenOrCreate(
    const char *name, size_t maxMessages, size_t maxMessageSize)
{
    try
    {
        return std::make_pair(
            std::unique_ptr<IpcQueue>(new IpcQueue(
                new IpcQueuePrivate(name, maxMessages, maxMessageSize))),
            QString());
    }
    catch (boost_ipc::interprocess_exception &ex)
    {
        return {nullptr, QString::fromLatin1(ex.what())};
    }
}

bool IpcQueue::remove(const char *name)
{
    return boost_ipc::message_queue::remove(name);
}

QByteArray IpcQueue::receive()
{
    // A single long blocking receive would never return on a queue whose
    // emulated mutex was poisoned by a force-killed peer, and the caller
    // could not observe shutdown requests. Wait in bounded slices instead.
    while (true)
    {
        auto result = this->receiveForWithStatus(OPERATION_TIMEOUT);
        if (result.status == ReceiveStatus::Received)
        {
            return std::move(result.data);
        }
        if (result.status == ReceiveStatus::Error)
        {
            return {};
        }
    }
}

QByteArray IpcQueue::receiveFor(std::chrono::milliseconds timeout)
{
    auto result = this->receiveForWithStatus(timeout);
    return result.status == ReceiveStatus::Received ? std::move(result.data)
                                                    : QByteArray{};
}

ReceiveResult IpcQueue::receiveForWithStatus(std::chrono::milliseconds timeout)
{
    try
    {
        const auto deadline =
            boost::posix_time::microsec_clock::universal_time() +
            boost::posix_time::milliseconds(timeout.count());
        auto buf = this->private_->receiveInto(deadline);
        if (buf.isEmpty())
        {
            return {ReceiveStatus::Timeout, {}};
        }
        return {ReceiveStatus::Received, std::move(buf)};
    }
    catch (boost_ipc::interprocess_exception &ex)
    {
        qCDebug(chatterinoNativeMessage)
            << "Failed to receive message:" << ex.what();
        std::this_thread::sleep_for(std::min(timeout, ERROR_BACKOFF));
        return {ReceiveStatus::Error, {}};
    }
}

}  // namespace chatterino::ipc
