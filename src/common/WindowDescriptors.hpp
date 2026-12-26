// SPDX-FileCopyrightText: 2020 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "common/ProviderId.hpp"
#include "util/MultiChannelIndicatorMode.hpp"

#include <QJsonObject>
#include <QList>
#include <QRect>
#include <QString>
#include <QUuid>

#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace chatterino {

/**
 * A WindowLayout contains one or more windows.
 * Only one of those windows can be the main window
 *
 * Each window contains a list of tabs.
 * Only one of those tabs can be marked as selected.
 *
 * Each tab contains a root node.
 * The root node is either a:
 *  - Split Node (for single-split tabs), or
 *  - Container Node (for multi-split tabs).
 *    This container node would then contain a list of nodes on its own, which could be split nodes or further container nodes
 **/

class IndirectChannel;
class Channel;

// from widgets/Window.hpp
enum class WindowType;

struct ChildChannelDescriptor {
    QString platform;
    QString channelName;
    bool anonymous = false;

    static ChildChannelDescriptor fromJson(const QJsonObject &obj);
    QJsonObject toJson() const;
};

struct SplitDescriptor {
    // Twitch or mentions or watching or live or automod or whispers or IRC
    QString type_;

    // Twitch Channel name or IRC channel name
    QString channelName_;

    // Twitch channel is joined through an anonymous read only IRC connection
    bool anonymous_{false};

    // IRC server
    int server_{-1};

    // Whether "Moderation Mode" (the sword icon) is enabled in this split or not
    bool moderationMode_{false};

    QString autoModChannelFilter_;
    QJsonObject activity;
    std::weak_ptr<Channel> copySource;

    std::optional<bool> spellCheckOverride;

    QList<QUuid> filters_;

    uint64_t kickChannelID = 0;
    uint64_t kickUserID = 0;
    uint64_t kickRoomID = 0;

    std::vector<ChildChannelDescriptor> children;

    MultiChannelIndicatorMode mcIndicator = MultiChannelIndicatorMode::None;
    uint32_t mcIndex = 0;

    static void loadFromJSON(SplitDescriptor &descriptor,
                             const QJsonObject &root, const QJsonObject &data);

    IndirectChannel decodeChannel() const;
};

struct SplitNodeDescriptor : SplitDescriptor {
    qreal flexH_ = 1;
    qreal flexV_ = 1;
    static SplitNodeDescriptor loadFromJSON(const QJsonObject &root);
};

struct ContainerNodeDescriptor;

using NodeDescriptor =
    std::variant<ContainerNodeDescriptor, SplitNodeDescriptor>;

struct ContainerNodeDescriptor {
    qreal flexH_ = 1;
    qreal flexV_ = 1;

    bool vertical_ = false;

    std::vector<NodeDescriptor> items_;
    static ContainerNodeDescriptor loadFromJSON(const QJsonObject &root,
                                                unsigned depth = 0);
};

struct TabDescriptor {
    static TabDescriptor loadFromJSON(const QJsonObject &root);

    QString customTitle_;
    QString customTabColor_;
    QString groupId_;
    int ungroupedIndex_ = -1;
    bool selected_{false};
    bool highlightsEnabled_{true};
    bool alwaysVisible_{false};

    std::optional<NodeDescriptor> rootNode_;
};

struct TabGroupDescriptor {
    QString id_;
    QString name_;
    QString colorMode_;
    QString color_;
    QString icon_;
    QString customIconPath_;
    bool collapsed_{false};
    bool muted_{false};
    bool openMenuOnClick_{false};
};

struct WindowDescriptor {
    enum class State {
        None,
        Minimized,
        Maximized,
    };

    WindowType type_;
    State state_ = State::None;

    QRect geometry_;

    std::vector<TabGroupDescriptor> tabGroups_;
    std::vector<TabDescriptor> tabs_;
};

class WindowLayout
{
public:
    // A complete window layout has a single emote popup position that is shared among all windows
    QRect emotePopupBounds_;

    std::vector<WindowDescriptor> windows_;

    /// Selects the split containing the channel specified by @a name for the specified
    /// @a provider. Currently, only Twitch is supported as the provider
    /// and special channels (such as /mentions) are ignored.
    ///
    /// Tabs with fewer splits are preferred.
    /// Channels without filters are preferred.
    ///
    /// If no split with the channel exists, a new one is added.
    /// If no window exists, a new one is added.
    void activateOrAddChannel(ProviderId provider, const QString &name);
    static WindowLayout loadFromFile(const QString &path);
};

}  // namespace chatterino
