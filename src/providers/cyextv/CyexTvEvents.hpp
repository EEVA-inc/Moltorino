#pragma once

#include "common/websockets/WebSocketPool.hpp"

#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <chrono>
#include <deque>
#include <functional>
#include <optional>

namespace chatterino::cyextv {

/// The connection to cyex.tv's event socket. It connects while there are
/// topics, and reconnects on its own.
class EventClient final : public QObject
{
public:
    struct Callbacks {
        std::function<void(const QString &type, const QJsonObject &data)> event;
        /// Events may have been missed, so everything should be loaded again
        std::function<void()> missedEvents;
    };

    EventClient(QString url, Callbacks callbacks, QObject *parent);
    ~EventClient() override;

    void setTopics(QSet<QString> topics);
    /// Tells the server about new topics right away. Returns how long to wait
    /// before asking for something that should be followed already, or 0.
    std::chrono::milliseconds flush();

private:
    class Listener;

    void connectSocket();
    void disconnectSocket();
    void scheduleReconnect(std::chrono::milliseconds minimum);
    void onMessage(const QByteArray &data);
    void onClosed();
    void syncTopics();
    /// Returns false if it has to wait, and continues on its own then
    bool sendTopics(const QString &op, const QStringList &topics);
    void send(const QString &op, const QJsonObject &data);

    const QString url_;
    const Callbacks callbacks_;

    QSet<QString> topics_;
    QSet<QString> subscribed_;
    qsizetype maxTopics_ = 500;

    std::optional<WebSocketPool> pool_;
    WebSocketHandle socket_;
    /// Tells messages of the current connection apart from older ones
    int connection_ = 0;
    bool connected_ = false;
    bool ready_ = false;
    bool wasReady_ = false;
    int attempts_ = 0;
    std::chrono::steady_clock::time_point connectedAt_;
    /// Something was looked up before the first connection was ready
    bool lookedUpEarly_ = false;
    /// When the latest frames were sent
    std::deque<std::chrono::steady_clock::time_point> sentFrames_;

    QTimer syncTimer_;
    QTimer reconnectTimer_;
    /// Fires when the server has been silent for too long
    QTimer watchdog_;
    std::chrono::milliseconds silenceLimit_{65'000};
};

}  // namespace chatterino::cyextv
