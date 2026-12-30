#pragma once

#include "providers/cyextv/CyexTvData.hpp"

#include <QByteArray>
#include <QObject>
#include <QTimer>

#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

namespace chatterino::cyextv {

struct LookupUser {
    PlatformId key;
    QString login;
    /// How often a lookup with this user failed
    int failures = 0;
};

/// Reads a Retry-After header in seconds. It's 0 if there is no usable value, and
/// at most 5 minutes.
std::chrono::seconds parseRetryAfter(const QByteArray &header);
/// `wait` and up to 2 seconds more, so that clients that were turned away
/// together don't come back together
std::chrono::milliseconds spreadOut(std::chrono::milliseconds wait);

/// Collects users to look up and sends them in batches, so that a busy chat
/// needs one request instead of one per chatter.
class LookupQueue final : public QObject
{
public:
    /// With `retry`, the batch is sent again later. Nothing is sent before
    /// `retryAfter` is over.
    using Done =
        std::function<void(bool retry, std::chrono::seconds retryAfter)>;
    /// All users in a batch are from the same platform
    using Send = std::function<void(std::vector<LookupUser> users, Done done)>;
    /// Called before a batch is sent. Returns how long it has to wait.
    using Prepare = std::function<std::chrono::milliseconds()>;

    static constexpr size_t BATCH_SIZE = 100;

    LookupQueue(Send send, QObject *parent, Prepare prepare = {});

    /// Queues the user unless they were looked up recently.
    /// This can be called from any thread.
    void add(const LookupUser &user);
    /// Queues the user even if they were looked up recently
    void refresh(const LookupUser &user);
    /// Drops everyone who is waiting, including batches that would be retried
    void clear();

private:
    using Clock = std::chrono::steady_clock;

    void schedule(std::chrono::milliseconds delay);
    void sendNext();

    Send send_;
    Prepare prepare_;
    QTimer timer_;
    bool busy_ = false;
    /// Only the first answer to this batch counts
    int batch_ = 0;
    int failures_ = 0;
    /// The server asked us to wait until then
    Clock::time_point notBefore_;

    std::mutex mutex_;
    std::deque<LookupUser> waiting_;
    /// When a user may be looked up again
    PlatformMap<Clock::time_point> known_;
};

}  // namespace chatterino::cyextv
