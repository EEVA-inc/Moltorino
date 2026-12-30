#pragma once

#include "providers/cyextv/CyexTvData.hpp"
#include "providers/cyextv/CyexTvEvents.hpp"
#include "providers/cyextv/CyexTvLookup.hpp"
#include "providers/cyextv/CyexTvNameFonts.hpp"

#include <pajlada/signals/signal.hpp>
#include <pajlada/signals/signalholder.hpp>
#include <QObject>
#include <QStringList>
#include <QSet>
#include <QTimer>

#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace chatterino {

class Channel;

/// Emotes, emote modifiers, badges, name paints and name fonts from cyex.tv.
///
/// Every getter returns nothing if its setting is off, and nothing is requested
/// for features that are off. The getters can be called from any thread except
/// for nameFont(). Everything else has to be called from the GUI thread.
class CyexTv final : public QObject
{
public:
    using Platform = cyextv::Platform;
    using PlatformId = cyextv::PlatformId;

    /// Where the data comes from. This is only changed in tests.
    struct Endpoints {
        QString api = QStringLiteral("https://api.cyex.tv/v1");
        QString events = QStringLiteral("wss://api.cyex.tv/v1/events");
        /// The name of the files in the cache. Empty turns it off.
        QString cache = QStringLiteral("cyextv");
    };

    CyexTv();
    explicit CyexTv(Endpoints endpoints);
    ~CyexTv() override;

    /// Starts loading, and follows the settings and the logged in users
    void initialize();

    // Emotes

    std::shared_ptr<const EmoteMap> globalEmotes() const;
    std::shared_ptr<const EmoteMap> channelEmotes(
        const PlatformId &channel) const;
    /// The user's own emotes and those they earned in events
    std::shared_ptr<const EmoteMap> personalEmotes(
        const PlatformId &user) const;
    /// Whether the channel shows personal emotes
    bool allowsPersonalEmotes(const PlatformId &channel) const;

    EmotePtr globalEmote(const EmoteName &name) const;
    EmotePtr channelEmote(const PlatformId &channel,
                          const EmoteName &name) const;
    EmotePtr personalEmote(const PlatformId &channel, const PlatformId &user,
                           const EmoteName &name) const;

    /// Splits `Name+w`. Returns nothing if `word` doesn't have modifiers, or if
    /// they are off. Modifiers the channel doesn't allow are left out.
    std::optional<cyextv::ModifiedName> parseModifiedName(
        const PlatformId &channel, const QString &word) const;

    struct UsableEmotes {
        std::shared_ptr<const EmoteMap> personal = EMPTY_EMOTE_MAP;
        std::shared_ptr<const EmoteMap> channel = EMPTY_EMOTE_MAP;
        std::shared_ptr<const EmoteMap> global = EMPTY_EMOTE_MAP;
    };
    /// The emotes the current user can use in `channel`. This is empty if the
    /// channel isn't from Twitch or Kick. In whispers, it's the global ones.
    static UsableEmotes usableEmotes(const Channel *channel);
    /// The ID of a Twitch or Kick channel
    static std::optional<PlatformId> channelId(const Channel *channel);

    // Channels

    /// Loads the channel's emotes and keeps them up to date until it's left
    void joinChannel(const PlatformId &id, std::weak_ptr<Channel> channel);
    void leaveChannel(const PlatformId &id);
    void reloadChannel(const PlatformId &id);
    void reloadGlobalEmotes();

    // Users

    /// Looks up what the user shows and their emotes, unless that was done
    /// recently. This can be called from any thread.
    void userSeen(const PlatformId &channel, const PlatformId &user,
                  const QString &login);

    EmotePtr badge(const PlatformId &user) const;
    std::shared_ptr<Paint> paint(Platform platform, const QString &login) const;
    /// The user's name font based on `base`. Returns nothing if they don't have
    /// one, if it isn't loaded yet, or if it can't draw all of `text`.
    std::optional<QFont> nameFont(Platform platform, const QString &login,
                                  const QString &text, const QFont &base);

    /// Looks up the user's avatar. `done` gets its address, which is empty if
    /// the user doesn't have one or if the request failed. If the server is
    /// busy, `done` is called again with the result of a later try.
    void loadAvatar(const PlatformId &user,
                    std::function<void(const QString &url)> done);

    /// A user's badge, paint or font changed
    pajlada::Signals::NoArgSignal cosmeticsChanged;

    // Results of the requests

    void setGlobalEmotes(cyextv::EmoteSet set);
    /// With `announce`, the channel gets a message about what changed
    void setChannel(const PlatformId &id, const cyextv::ChannelInfo &info,
                    const cyextv::EmoteSet &set, bool announce);
    void setPersonalEmotes(
        std::span<const cyextv::LookupUser> users,
        const std::unordered_map<QString, std::shared_ptr<const EmoteMap>>
            &emotes);
    void setCatalog(cyextv::Catalog catalog);
    void setUserCosmetics(
        std::span<const cyextv::LookupUser> users,
        const std::unordered_map<QString, cyextv::UserCosmetics> &cosmetics);
    void handleEvent(const QString &type, const QJsonObject &data);

private:
    struct ChannelState {
        int joins = 0;
        std::weak_ptr<Channel> channel;
        bool loaded = false;
        /// The user asked for it and gets a message once it's done
        bool reloading = false;
        cyextv::ChannelInfo info;
        cyextv::EmoteSet set;
        /// Only the answer to this request counts
        int request = 0;
        int failures = 0;
    };

    using OnSuccess = std::function<void(const QJsonObject &)>;
    struct Failure {
        std::optional<int> status;
        /// How long the server wants us to wait, or 0
        std::chrono::seconds retryAfter{};
    };
    using OnError = std::function<void(const Failure &failure)>;

    static bool wantsChannels();
    static bool wantsCosmetics();

    void followSettings();
    void followAccounts();

    void get(const QString &path, OnSuccess onSuccess, OnError onError);

    /// Spreads out the requests when many channels are joined at once
    void enqueueChannel(const PlatformId &id);
    void requestChannel(const PlatformId &id, bool announce);
    void requestChannelSet(const PlatformId &id, int request,
                           const QJsonObject &channel, bool announce);
    void channelLoaded(const PlatformId &id, const QJsonObject &channel,
                       const QJsonObject &set, bool announce);
    void retryChannel(const PlatformId &id, int request);
    bool isLatestRequest(const PlatformId &id, int request) const;
    void requestCatalog();
    void requestPersonalEmotes(std::vector<cyextv::LookupUser> users,
                               cyextv::LookupQueue::Done done);
    void requestAvatar(const PlatformId &user,
                       std::function<void(const QString &url)> done,
                       bool retry);
    void requestUserCosmetics(std::vector<cyextv::LookupUser> users,
                              cyextv::LookupQueue::Done done);

    /// Shows the emotes from the last time until the current ones are loaded
    void loadCachedGlobalEmotes();
    void loadCachedChannel(const PlatformId &id);

    void reloadChannels();
    void reloadEverything();
    /// Loads the channel again soon, once for many changes in a row
    void channelChanged(const PlatformId &id);
    void refreshUser(const cyextv::LookupUser &user);
    /// Shows what an event said about the user
    void changeCosmetics(const cyextv::LookupUser &user,
                         const cyextv::UserCosmetics &cosmetics);
    /// Loads the catalog again if it doesn't have all of these
    void findInCatalog(const cyextv::UserCosmetics &cosmetics);
    void refreshOwnUsers();
    void updateTopics();
    /// Follows everyone who is about to be looked up, so that no change is
    /// missed in between. Returns how long the lookup has to wait for that.
    std::chrono::milliseconds followFirst();
    /// Follows the live changes of someone who wrote a message
    void watchUser(const cyextv::LookupUser &user);
    std::vector<cyextv::LookupUser> watchedUsers() const;
    void scheduleRelayout();

    const cyextv::UserCosmetics *findCosmetics(Platform platform,
                                               const QString &login) const;

    const Endpoints endpoints_;
    pajlada::Signals::SignalHolder signalHolder_;

    /// Protects the data below
    mutable std::shared_mutex mutex_;
    cyextv::EmoteSet global_;
    cyextv::PlatformMap<ChannelState> channels_;
    cyextv::PlatformMap<std::shared_ptr<const EmoteMap>> personalEmotes_;
    cyextv::Catalog catalog_;
    /// Users that show something, by ID and by login
    cyextv::PlatformMap<cyextv::UserCosmetics> userCosmetics_;
    cyextv::PlatformMap<cyextv::UserCosmetics> loginCosmetics_;
    /// The users who wrote most recently, the latest one last
    std::vector<cyextv::LookupUser> watchedUsers_;

    std::deque<PlatformId> queuedChannels_;
    QTimer requestTimer_;
    cyextv::PlatformMap<bool> changedChannels_;
    /// Users with an event since the latest lookup was sent. Its answer could
    /// be older than the event.
    cyextv::PlatformMap<bool> changedUsers_;
    /// Cosmetics the catalog was already loaded again for
    QSet<QString> missingCosmetics_;
    std::chrono::steady_clock::time_point avatarsNotBefore_;
    QTimer changedTimer_;
    QTimer globalTimer_;
    QTimer catalogTimer_;
    QTimer relayoutTimer_;
    QTimer topicsTimer_;

    /// Only the answers to the latest requests count
    int globalRequest_ = 0;
    int catalogRequest_ = 0;
    int globalFailures_ = 0;
    int catalogFailures_ = 0;
    /// Shared by all channels, so that an answer from before a channel was left
    /// doesn't count after it's joined again
    int lastChannelRequest_ = 0;

    cyextv::LookupQueue personalQueue_;
    cyextv::LookupQueue cosmeticsQueue_;
    cyextv::NameFonts nameFonts_;
    cyextv::EventClient events_;
};

}  // namespace chatterino
