#include "providers/cyextv/CyexTvBadgeElement.hpp"

#include "Application.hpp"
#include "providers/cyextv/CyexTv.hpp"

namespace {

using namespace chatterino;

EmotePtr findBadge(const cyextv::PlatformId &user)
{
    const auto *cyexTv = getApp()->getCyexTv();
    return cyexTv ? cyexTv->badge(user) : nullptr;
}

}  // namespace

namespace chatterino {

using namespace Qt::Literals::StringLiterals;

CyexTvBadgeElement::CyexTvBadgeElement(cyextv::PlatformId user)
    : BadgeElement(findBadge(user), MessageElementFlag::BadgeCyexTv)
    , user_(std::move(user))
{
}

void CyexTvBadgeElement::addToContainer(MessageLayoutContainer &container,
                                        const MessageLayoutContext &ctx)
{
    const auto badge = findBadge(this->user_);
    if (!badge)
    {
        // The old badge has to stay, as it can still be visible in other splits
        return;
    }
    this->emote_ = badge;
    BadgeElement::addToContainer(container, ctx);
}

std::unique_ptr<MessageElement> CyexTvBadgeElement::clone() const
{
    auto element = std::make_unique<CyexTvBadgeElement>(this->user_);
    element->cloneFrom(*this);
    return element;
}

QJsonObject CyexTvBadgeElement::toJson() const
{
    auto base =
        this->emote_ ? BadgeElement::toJson() : MessageElement::toJson();
    base["type"_L1] = u"CyexTvBadgeElement"_s;
    return base;
}

const QString &CyexTvBadgeElement::getDefaultTooltip() const
{
    return this->emote_ ? BadgeElement::getDefaultTooltip()
                        : MessageElement::getDefaultTooltip();
}

}  // namespace chatterino
