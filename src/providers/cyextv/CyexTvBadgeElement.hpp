#pragma once

#include "messages/MessageElement.hpp"
#include "providers/cyextv/CyexTvData.hpp"

namespace chatterino {

/// The badge a user picked on cyex.tv. What a user shows is often only known
/// after their first message was added, so this looks it up on every layout and
/// takes no space without a badge.
class CyexTvBadgeElement final : public BadgeElement
{
public:
    explicit CyexTvBadgeElement(cyextv::PlatformId user);

    void addToContainer(MessageLayoutContainer &container,
                        const MessageLayoutContext &ctx) override;

    std::unique_ptr<MessageElement> clone() const override;

    QJsonObject toJson() const override;

protected:
    const QString &getDefaultTooltip() const override;

private:
    const cyextv::PlatformId user_;
};

}  // namespace chatterino
