#include "providers/cyextv/CyexTvLookup.hpp"

#include "util/PostToThread.hpp"

#include <algorithm>

namespace chatterino::cyextv {

using namespace std::chrono_literals;

namespace {

constexpr auto COLLECT_TIME = 250ms;
constexpr auto BATCH_SPACING = 500ms;
constexpr auto LIFETIME = 10min;
constexpr auto ANSWER_TIMEOUT = 1min;
/// After that, a user is only looked up again once LIFETIME is over
constexpr int MAX_FAILURES = 6;
constexpr size_t MAX_WAITING = 10'000;
constexpr size_t MAX_KNOWN = 50'000;

}  // namespace

LookupQueue::LookupQueue(Send send, QObject *parent)
    : QObject(parent)
    , send_(std::move(send))
{
    this->timer_.setSingleShot(true);
    QObject::connect(&this->timer_, &QTimer::timeout, this,
                     &LookupQueue::sendNext);
}

void LookupQueue::add(const LookupUser &user)
{
    if (user.key.id.isEmpty())
    {
        return;
    }
    {
        const auto now = Clock::now();
        std::lock_guard lock(this->mutex_);
        if (this->waiting_.size() >= MAX_WAITING)
        {
            return;
        }
        if (this->known_.size() >= MAX_KNOWN)
        {
            std::erase_if(this->known_, [now](const auto &entry) {
                return entry.second <= now;
            });
            if (this->known_.size() >= MAX_KNOWN)
            {
                // Don't go through everyone again for the next message
                this->known_.clear();
            }
        }
        auto &expiry = this->known_[user.key];
        if (expiry > now)
        {
            return;
        }
        expiry = now + LIFETIME;
        this->waiting_.push_back(user);
    }
    postToThread(
        [this] {
            this->schedule(COLLECT_TIME);
        },
        this);
}

void LookupQueue::refresh(const LookupUser &user)
{
    {
        std::lock_guard lock(this->mutex_);
        if (std::ranges::any_of(this->waiting_, [&](const auto &other) {
                return other.key == user.key;
            }))
        {
            return;
        }
        this->known_.erase(user.key);
    }
    this->add(user);
}

void LookupQueue::clear()
{
    std::lock_guard lock(this->mutex_);
    this->waiting_.clear();
    this->known_.clear();
}

void LookupQueue::schedule(std::chrono::milliseconds delay)
{
    if (!this->busy_ && !this->timer_.isActive())
    {
        this->timer_.start(delay);
    }
}

void LookupQueue::sendNext()
{
    std::vector<LookupUser> batch;
    {
        std::lock_guard lock(this->mutex_);
        if (this->waiting_.empty())
        {
            return;
        }
        const auto platform = this->waiting_.front().key.platform;
        std::erase_if(this->waiting_, [&](const auto &user) {
            if (batch.size() >= BATCH_SIZE || user.key.platform != platform)
            {
                return false;
            }
            batch.push_back(user);
            return true;
        });
    }

    this->busy_ = true;
    const auto done = [this, batch, id = ++this->batch_](bool retry) {
        if (!this->busy_ || id != this->batch_)
        {
            return;
        }
        this->busy_ = false;
        auto delay = std::chrono::milliseconds(BATCH_SPACING);
        if (!retry)
        {
            this->failures_ = 0;
        }
        else
        {
            // 5 s, 10 s, 20 s, ... up to about 5 minutes
            delay = 5s * (1 << std::min(this->failures_, 6));
            this->failures_++;
        }
        {
            std::lock_guard lock(this->mutex_);
            if (retry)
            {
                for (auto user : batch)
                {
                    // clear() forgets everyone
                    if (++user.failures < MAX_FAILURES &&
                        this->known_.contains(user.key))
                    {
                        this->waiting_.push_back(std::move(user));
                    }
                }
            }
            if (this->waiting_.empty())
            {
                return;
            }
        }
        this->schedule(delay);
    };
    // Cancelled requests never answer
    QTimer::singleShot(ANSWER_TIMEOUT, this, [done] {
        done(true);
    });
    this->send_(batch, done);
}

}  // namespace chatterino::cyextv
