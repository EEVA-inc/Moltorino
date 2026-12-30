#include "providers/cyextv/CyexTvEvents.hpp"

#include "common/QLogging.hpp"
#include "util/PostToThread.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>

#include <algorithm>

namespace chatterino::cyextv {

using namespace std::chrono_literals;
using namespace Qt::Literals::StringLiterals;

namespace {

/// Keeps a frame well below the server's limit of 16 KB
constexpr qsizetype TOPICS_PER_FRAME = 100;

}  // namespace

class EventClient::Listener final : public WebSocketListener
{
public:
    Listener(EventClient *client, int connection)
        : client_(client)
        , connection_(connection)
    {
    }

    void onOpen() override
    {
    }

    void onTextMessage(QByteArray data) override
    {
        this->post([data = std::move(data)](EventClient &client) {
            client.onMessage(data);
        });
    }

    void onBinaryMessage(QByteArray /*data*/) override
    {
    }

    void onClose(std::unique_ptr<WebSocketListener> /*self*/) override
    {
        this->post([](EventClient &client) {
            client.onClosed();
        });
    }

private:
    void post(std::function<void(EventClient &)> fn)
    {
        // This is called from the pool's thread. If the pool didn't shut down
        // in time, that can be after the client is gone.
        postToThread([client = this->client_, connection = this->connection_,
                      fn = std::move(fn)] {
            if (client && client->connection_ == connection)
            {
                fn(*client);
            }
        });
    }

    QPointer<EventClient> client_;
    int connection_{};
};

EventClient::EventClient(QString url, Callbacks callbacks, QObject *parent)
    : QObject(parent)
    , url_(std::move(url))
    , callbacks_(std::move(callbacks))
{
    for (auto *timer :
         {&this->syncTimer_, &this->reconnectTimer_, &this->watchdog_})
    {
        timer->setSingleShot(true);
    }
    this->syncTimer_.setInterval(250ms);
    QObject::connect(&this->syncTimer_, &QTimer::timeout, this,
                     &EventClient::syncTopics);
    QObject::connect(&this->reconnectTimer_, &QTimer::timeout, this,
                     &EventClient::connectSocket);
    QObject::connect(&this->watchdog_, &QTimer::timeout, this, [this] {
        qCDebug(chatterinoCyextv) << "Event socket timed out";
        this->disconnectSocket();
        this->scheduleReconnect(0ms);
    });
}

EventClient::~EventClient()
{
    this->disconnectSocket();
    this->pool_.reset();
}

void EventClient::setTopics(QSet<QString> topics)
{
    this->topics_ = std::move(topics);
    if (!this->syncTimer_.isActive())
    {
        this->syncTimer_.start();
    }
}

void EventClient::syncTopics()
{
    if (this->topics_.isEmpty())
    {
        this->reconnectTimer_.stop();
        this->disconnectSocket();
        this->wasReady_ = false;
        return;
    }
    if (!this->connected_)
    {
        if (!this->reconnectTimer_.isActive())
        {
            this->connectSocket();
        }
        return;
    }
    if (!this->ready_)
    {
        return;
    }

    const auto sendTopics = [this](const QString &op, const QStringList &all) {
        for (qsizetype i = 0; i < all.size(); i += TOPICS_PER_FRAME)
        {
            this->send(op, {{u"topics"_s, QJsonArray::fromStringList(
                                              all.mid(i, TOPICS_PER_FRAME))}});
        }
    };

    const auto removed = (this->subscribed_ - this->topics_).values();
    sendTopics(u"unsubscribe"_s, removed);
    this->subscribed_.intersect(this->topics_);

    auto added = (this->topics_ - this->subscribed_).values();
    const auto space =
        std::max<qsizetype>(0, this->maxTopics_ - this->subscribed_.size());
    if (added.size() > space)
    {
        // Only possible with hundreds of channels. The others matter more.
        std::ranges::stable_partition(added, [](const auto &topic) {
            return !topic.startsWith(u"channel:");
        });
        added.resize(space);
    }
    sendTopics(u"subscribe"_s, added);
    this->subscribed_.unite(QSet(added.begin(), added.end()));
}

void EventClient::connectSocket()
{
    if (!this->pool_)
    {
        this->pool_.emplace(u"cyex.tv"_s);
    }
    this->connection_++;
    this->connected_ = true;
    this->ready_ = false;
    this->subscribed_.clear();
    this->watchdog_.start(this->silenceLimit_);
    this->socket_ = this->pool_->createSocket(
        {
            .url = QUrl(this->url_),
            .maxMessageBytes = 1024 * 1024,
        },
        std::make_unique<Listener>(this, this->connection_));
}

void EventClient::disconnectSocket()
{
    this->connection_++;
    this->connected_ = false;
    this->ready_ = false;
    this->watchdog_.stop();
    this->socket_.close();
}

void EventClient::scheduleReconnect(std::chrono::milliseconds minimum)
{
    // 1 s, 2 s, 4 s, ... up to a minute, spread out so that not every client
    // comes back at the same time
    const auto step = 1000ms * (1 << std::min(this->attempts_, 6));
    this->attempts_++;
    const auto delay = std::min<std::chrono::milliseconds>(step, 60s) *
                       QRandomGenerator::global()->bounded(80, 121) / 100;
    this->reconnectTimer_.start(std::max(minimum, delay));
}

void EventClient::onClosed()
{
    this->disconnectSocket();
    this->scheduleReconnect(0ms);
}

void EventClient::onMessage(const QByteArray &data)
{
    this->watchdog_.start(this->silenceLimit_);

    const auto frame = QJsonDocument::fromJson(data).object();
    const auto op = frame["op"_L1].toString();
    const auto body = frame["d"_L1].toObject();
    if (op == u"dispatch")
    {
        const auto type = body["type"_L1].toString();
        if (type == u"resync")
        {
            this->callbacks_.missedEvents();
        }
        else
        {
            this->callbacks_.event(type, body["data"_L1].toObject());
        }
    }
    else if (op == u"heartbeat")
    {
        this->attempts_ = 0;
        this->send(u"heartbeat"_s, {});
    }
    else if (op == u"hello")
    {
        const std::chrono::milliseconds interval{
            body["heartbeat_interval"_L1].toInt(20'000)};
        this->silenceLimit_ =
            std::clamp<std::chrono::milliseconds>(interval, 1s, 5min) * 3 + 5s;
        this->watchdog_.start(this->silenceLimit_);
        this->maxTopics_ = std::max(1, body["max_subscriptions"_L1].toInt(500));
        this->ready_ = true;
        this->syncTopics();
        if (this->wasReady_ || this->attempts_ > 0)
        {
            this->callbacks_.missedEvents();
        }
        this->wasReady_ = true;
    }
    else if (op == u"reconnect")
    {
        const auto wait = std::clamp(body["retry_in_ms"_L1].toInt(), 0, 60'000);
        this->disconnectSocket();
        this->scheduleReconnect(std::chrono::milliseconds(wait));
    }
    else if (op == u"error")
    {
        qCWarning(chatterinoCyextv)
            << "Event socket error:" << body["code"_L1].toString()
            << body["message"_L1].toString();
    }
}

void EventClient::send(const QString &op, const QJsonObject &data)
{
    this->socket_.sendText(QJsonDocument(QJsonObject{
                                             {u"op"_s, op},
                                             {u"d"_s, data},
                                         })
                               .toJson(QJsonDocument::Compact));
}

}  // namespace chatterino::cyextv
