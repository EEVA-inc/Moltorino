#pragma once

#include "controllers/ignores/HiddenUser.hpp"
#include "providers/twitch/ActivityFeed.hpp"
#include "util/MultiChannel.hpp"

#include <pajlada/signals/scoped-connection.hpp>
#include <QHash>
#include <QJsonObject>
#include <QSet>

#include <array>
#include <utility>
#include <vector>

namespace chatterino::activityfeed {

struct OpenChatFilter {
    QStringList excludedPlatforms;
    QStringList names;

    bool empty() const;
};

struct Config {
    bool allOpen = false;
    QList<MultiChannel::Spec> channels;
    QSet<EventType> disabled{EventType::Follow, EventType::Share};
    std::array<int, 4> minimum{};
    QStringList hiddenUsers;
    QList<HiddenUser> hiddenAccounts;
    OpenChatFilter openChatFilter;

    bool accepts(EventType type, MessagePlatform platform, const QString &login,
                 const QString &userID, double amount) const;
    QJsonObject toJson() const;
    static Config fromJson(const QJsonObject &obj);
};

class Feed final : public Channel
{
public:
    static std::shared_ptr<Feed> create(Config config);
    static std::shared_ptr<Feed> restore(const QJsonObject &obj);
    std::shared_ptr<Feed> duplicate() const;
    ~Feed() override;

    const Config &config() const;
    const QList<ChannelPtr> &sources() const;
    void setConfig(Config config);
    std::optional<EventType> eventType(const MessagePtr &message) const;

    static QList<ChannelPtr> openChannels();
    static QList<std::shared_ptr<Feed>> liveFeeds();
    static ChannelPtr findOpen();
    static std::optional<MultiChannel::Spec> sourceSpec(
        const ChannelPtr &channel);
    static void layoutChanged();
    static QList<std::shared_ptr<Feed>> recipients(
        Channel &source, EventType type, MessagePlatform platform,
        const QString &login, const QString &userID, double amount);
    void appendEvent(Channel &source, const MessagePtr &message, EventType type,
                     double amount, MessageContext context);
    void replaceYouTubeEvent(const QString &chatID, const QString &messageID,
                             const MessagePtr &replacement);
    ChannelPtr sourceFor(const Message &message) const;

private:
    Feed();
    void setSources(QList<ChannelPtr> channels);
    void messageRemovedFromStart(const MessagePtr &message) override;

    struct Entry {
        std::weak_ptr<Channel> source;
        EventType type;
        double amount;
        QString youtubeChatID;
        QStringList youtubeMessageIDs;
        QStringList youtubeAliases;
    };

    void appendEntry(const MessagePtr &message, const Entry &entry,
                     MessageContext context);
    Config config_;
    QList<ChannelPtr> sources_;
    std::vector<pajlada::Signals::ScopedConnection> sourceConnections_;
    QList<ChannelPtr> followSources_;
    QHash<const Message *, Entry> entries_;
    QHash<std::pair<QString, QString>, const Message *> youtubeMessages_;
};

}  // namespace chatterino::activityfeed
