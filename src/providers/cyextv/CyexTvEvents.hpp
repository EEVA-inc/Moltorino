#pragma once

#include "common/websockets/WebSocketPool.hpp"

#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <chrono>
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

private:
    class Listener;

    void connectSocket();
    void disconnectSocket();
    void scheduleReconnect(std::chrono::milliseconds minimum);
    void onMessage(const QByteArray &data);
    void onClosed();
    void syncTopics();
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

    QTimer syncTimer_;
    QTimer reconnectTimer_;
    /// Fires when the server has been silent for too long
    QTimer watchdog_;
    std::chrono::milliseconds silenceLimit_{65'000};
};

}  // namespace chatterino::cyextv
