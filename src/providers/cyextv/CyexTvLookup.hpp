#pragma once

#include "providers/cyextv/CyexTvData.hpp"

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

/// Collects users to look up and sends them in batches, so that a busy chat
/// needs one request instead of one per chatter.
class LookupQueue final : public QObject
{
public:
    /// With `retry`, the batch is sent again later
    using Done = std::function<void(bool retry)>;
    /// All users in a batch are from the same platform
    using Send = std::function<void(std::vector<LookupUser> users, Done done)>;

    static constexpr size_t BATCH_SIZE = 100;

    LookupQueue(Send send, QObject *parent);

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
    QTimer timer_;
    bool busy_ = false;
    /// Only the first answer to this batch counts
    int batch_ = 0;
    int failures_ = 0;

    std::mutex mutex_;
    std::deque<LookupUser> waiting_;
    /// When a user may be looked up again
    PlatformMap<Clock::time_point> known_;
};

}  // namespace chatterino::cyextv
