#include "providers/cyextv/CyexTv.hpp"

#include "controllers/accounts/AccountController.hpp"
#include "controllers/highlights/HighlightController.hpp"
#include "controllers/recording/ChatRecordingMessage.hpp"
#include "controllers/sound/NullBackend.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/layouts/MessageLayoutContainer.hpp"
#include "messages/layouts/MessageLayoutContext.hpp"
#include "messages/layouts/MessageLayoutElement.hpp"
#include "messages/Message.hpp"
#include "messages/MessageElement.hpp"
#include "messages/NamePaint.hpp"
#include "mocks/BaseApplication.hpp"
#include "mocks/ChatterinoBadges.hpp"
#include "mocks/EmoteController.hpp"
#include "mocks/LinkResolver.hpp"
#include "mocks/Logging.hpp"
#include "mocks/TwitchIrcServer.hpp"
#include "mocks/UserData.hpp"
#include "providers/bttv/BttvBadges.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/cyextv/CyexTvBadgeElement.hpp"
#include "providers/cyextv/CyexTvPaint.hpp"
#include "providers/ffz/FfzBadges.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/kick/KickMessageBuilder.hpp"
#include "providers/moltorino/MoltorinoSupporterBadges.hpp"
#include "providers/seventv/SeventvBadges.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvPaints.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/TwitchBadges.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/WindowManager.hpp"
#include "Test.hpp"
#include "util/BoostJsonWrap.hpp"
#include "util/VectorMessageSink.hpp"

#include <boost/json/parse.hpp>
#include <IrcMessage>
#include <pajlada/signals/scoped-connection.hpp>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPainter>
#include <QPointer>
#include <QSet>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>

#include <chrono>

namespace chatterino {

class TwitchChannelTestAccess
{
public:
    static void setRoomId(TwitchChannel &channel, const QString &roomId)
    {
        channel.setRoomId(roomId);
    }
};

}  // namespace chatterino

using namespace chatterino;
using namespace chatterino::cyextv;
using namespace Qt::Literals::StringLiterals;
using namespace std::chrono_literals;

namespace {

const PlatformId CHANNEL{Platform::Twitch, u"11148817"_s};
const PlatformId USER{Platform::Twitch, u"129546453"_s};

/// Answers GET and POST requests with fixed JSON documents
class FakeApi
{
public:
    FakeApi()
    {
        QObject::connect(&this->server_, &QTcpServer::newConnection, [this] {
            auto *socket = this->server_.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket,
                             [this, socket] {
                                 this->onData(socket);
                             });
        });
        this->server_.listen(QHostAddress::LocalHost);
    }

    CyexTv::Endpoints endpoints() const
    {
        return {
            .api = u"http://127.0.0.1:"_s +
                   QString::number(this->server_.serverPort()),
            .events = u"ws://127.0.0.1:9"_s,
            .cache = {},
        };
    }

    int count(const QString &path) const
    {
        return static_cast<int>(this->requests.count(path));
    }

    /// Status line and headers for paths that fail
    QHash<QString, QByteArray> errors;
    /// Paths that are only answered once `answerHeld` is called
    QSet<QString> held;
    void answerHeld()
    {
        for (const auto &answer : std::exchange(this->heldAnswers_, {}))
        {
            answer();
        }
    }

    QHash<QString, QJsonObject> answers;
    QStringList requests;
    QList<QByteArray> bodies;

private:
    void onData(QTcpSocket *socket)
    {
        const auto data =
            socket->property("data").toByteArray() + socket->readAll();
        socket->setProperty("data", data);
        const auto headerEnd = data.indexOf("\r\n\r\n");
        if (headerEnd < 0)
        {
            return;
        }
        qsizetype length = 0;
        for (const auto &line : data.first(headerEnd).split('\n'))
        {
            if (line.toLower().startsWith("content-length:"))
            {
                length = line.sliced(15).trimmed().toLongLong();
            }
        }
        if (data.size() < headerEnd + 4 + length)
        {
            return;
        }

        const auto path = QString::fromLatin1(data.split(' ').at(1));
        this->requests.append(path);
        this->bodies.append(data.sliced(headerEnd + 4));
        const auto it = this->answers.constFind(path);
        const auto body = it == this->answers.constEnd()
                              ? QByteArray("{}")
                              : QJsonDocument(*it).toJson();
        const auto start = this->errors.value(
            path, it == this->answers.constEnd() ? "404 Not Found" : "200 OK");
        const auto answer = [socket = QPointer(socket), start, body] {
            if (!socket)
            {
                return;
            }
            socket->write("HTTP/1.1 " + start +
                          "\r\nContent-Type: application/json\r\n"
                          "Connection: close\r\nContent-Length: " +
                          QByteArray::number(body.size()) + "\r\n\r\n" + body);
            socket->disconnectFromHost();
        };
        if (this->held.contains(path))
        {
            this->heldAnswers_.push_back(answer);
        }
        else
        {
            answer();
        }
    }

    QTcpServer server_;
    std::vector<std::function<void()>> heldAnswers_;
};

/// A WebSocket server that says hello and collects what it's sent
class FakeEvents
{
public:
    explicit FakeEvents(int maxTopics = 500)
        : maxTopics_(maxTopics)
    {
        QObject::connect(&this->server_, &QTcpServer::newConnection, [this] {
            auto *socket = this->server_.nextPendingConnection();
            this->socket_ = socket;
            this->buffer_.clear();
            this->open_ = false;
            QObject::connect(socket, &QTcpSocket::readyRead, socket,
                             [this, socket] {
                                 this->buffer_ += socket->readAll();
                                 this->onData();
                             });
        });
        this->server_.listen(QHostAddress::LocalHost);
    }

    QString url() const
    {
        return u"ws://127.0.0.1:"_s +
               QString::number(this->server_.serverPort());
    }

    void send(const QString &op, const QJsonObject &data)
    {
        const auto text =
            QJsonDocument(QJsonObject{{u"op"_s, op}, {u"d"_s, data}})
                .toJson(QJsonDocument::Compact);
        ASSERT_LT(text.size(), 126);
        this->socket_->write(QByteArray("\x81") +
                             static_cast<char>(text.size()) + text);
    }

    struct Frame {
        std::chrono::steady_clock::time_point time;
        QString op;
        QStringList topics;
    };
    std::vector<Frame> frames;
    std::function<void(const Frame &)> onFrame;
    /// What the client follows
    QSet<QString> topics;
    qsizetype mostTopics = 0;

private:
    void onData()
    {
        if (!this->open_)
        {
            const auto end = this->buffer_.indexOf("\r\n\r\n");
            if (end < 0)
            {
                return;
            }
            QByteArray key;
            for (const auto &line : this->buffer_.first(end).split('\n'))
            {
                if (line.toLower().startsWith("sec-websocket-key:"))
                {
                    key = line.sliced(18).trimmed();
                }
            }
            this->buffer_.remove(0, end + 4);
            const auto accept = QCryptographicHash::hash(
                key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
                QCryptographicHash::Sha1);
            this->socket_->write("HTTP/1.1 101 Switching Protocols\r\n"
                                 "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Accept: " +
                                 accept.toBase64() + "\r\n\r\n");
            this->open_ = true;
            this->send(u"hello"_s,
                       {{u"heartbeat_interval"_s, 20'000},
                        {u"max_subscriptions"_s, this->maxTopics_}});
        }
        while (this->readFrame())
        {
        }
    }

    bool readFrame()
    {
        const auto byte = [this](qsizetype i) {
            return static_cast<uint8_t>(this->buffer_[i]);
        };
        if (this->buffer_.size() < 2)
        {
            return false;
        }
        qsizetype length = byte(1) & 0x7F;
        qsizetype start = 2;
        if (length == 126)
        {
            if (this->buffer_.size() < 4)
            {
                return false;
            }
            length = byte(2) << 8 | byte(3);
            start = 4;
        }
        if (this->buffer_.size() < start + 4 + length)
        {
            return false;
        }
        QByteArray text(length, '\0');
        for (qsizetype i = 0; i < length; i++)
        {
            text[i] =
                static_cast<char>(byte(start + 4 + i) ^ byte(start + i % 4));
        }
        const bool isText = (byte(0) & 0xF) == 1;
        this->buffer_.remove(0, start + 4 + length);
        if (!isText)
        {
            return true;
        }

        const auto json = QJsonDocument::fromJson(text).object();
        Frame frame{
            .time = std::chrono::steady_clock::now(),
            .op = json["op"_L1].toString(),
            .topics = {},
        };
        for (const auto topic : json["d"_L1]["topics"_L1].toArray())
        {
            frame.topics.append(topic.toString());
        }
        const QSet<QString> changed(frame.topics.begin(), frame.topics.end());
        if (frame.op == u"subscribe")
        {
            this->topics.unite(changed);
        }
        else if (frame.op == u"unsubscribe")
        {
            this->topics.subtract(changed);
        }
        this->mostTopics = std::max(this->mostTopics, this->topics.size());
        this->frames.push_back(frame);
        if (this->onFrame)
        {
            this->onFrame(frame);
        }
        return true;
    }

    int maxTopics_;
    QTcpServer server_;
    QPointer<QTcpSocket> socket_;
    QByteArray buffer_;
    bool open_ = false;
};

class MockApplication : public mock::BaseApplication
{
public:
    explicit MockApplication(const CyexTv::Endpoints &endpoints =
                                 {
                                     .api = u"http://127.0.0.1:9"_s,
                                     .events = u"ws://127.0.0.1:9"_s,
                                     .cache = {},
                                 })
        : highlights(this->settings, &this->accounts)
        , cyexTv(endpoints)
        , windowManager(this->args, this->paths_, this->settings, this->theme,
                        this->fonts)
    {
    }

    WindowManager *getWindows() override
    {
        return &this->windowManager;
    }

    EmoteController *getEmotes() override
    {
        return &this->emotes;
    }

    IUserDataController *getUserData() override
    {
        return &this->userData;
    }

    AccountController *getAccounts() override
    {
        return &this->accounts;
    }

    ITwitchIrcServer *getTwitch() override
    {
        return &this->twitch;
    }

    KickChatServer *getKickChatServer() override
    {
        return nullptr;
    }

    IChatterinoBadges *getChatterinoBadges() override
    {
        return &this->chatterinoBadges;
    }

    FfzBadges *getFfzBadges() override
    {
        return &this->ffzBadges;
    }

    BttvBadges *getBttvBadges() override
    {
        return &this->bttvBadges;
    }

    SeventvBadges *getSeventvBadges() override
    {
        return &this->seventvBadges;
    }

    SeventvPaints *getSeventvPaints() override
    {
        return &this->seventvPaints;
    }

    HighlightController *getHighlights() override
    {
        return &this->highlights;
    }

    SeventvPersonalEmotes *getSeventvPersonalEmotes() override
    {
        return &this->personalEmotes;
    }

    BttvEmotes *getBttvEmotes() override
    {
        return &this->bttvEmotes;
    }

    FfzEmotes *getFfzEmotes() override
    {
        return &this->ffzEmotes;
    }

    SeventvEmotes *getSeventvEmotes() override
    {
        return &this->seventvEmotes;
    }

    ILogging *getChatLogger() override
    {
        return &this->logging;
    }

    TwitchBadges *getTwitchBadges() override
    {
        return &this->twitchBadges;
    }

    ILinkResolver *getLinkResolver() override
    {
        return &this->linkResolver;
    }

    ISoundController *getSound() override
    {
        return &this->sound;
    }

    CyexTv *getCyexTv() override
    {
        return &this->cyexTv;
    }

    mock::EmptyLogging logging;
    AccountController accounts;
    mock::EmoteController emotes;
    mock::UserDataController userData;
    mock::MockTwitchIrcServer twitch;
    mock::ChatterinoBadges chatterinoBadges;
    FfzBadges ffzBadges;
    BttvBadges bttvBadges;
    SeventvBadges seventvBadges;
    SeventvPaints seventvPaints;
    HighlightController highlights;
    SeventvPersonalEmotes personalEmotes;
    BttvEmotes bttvEmotes;
    FfzEmotes ffzEmotes;
    SeventvEmotes seventvEmotes;
    TwitchBadges twitchBadges;
    mock::EmptyLinkResolver linkResolver;
    NullBackend sound;
    CyexTv cyexTv;
    WindowManager windowManager;
};

bool waitFor(const std::function<bool()> &condition,
             std::chrono::milliseconds timeout = 5s)
{
    QElapsedTimer timer;
    timer.start();
    while (!condition())
    {
        if (timer.durationElapsed() > timeout)
        {
            return false;
        }
        QEventLoop loop;
        QTimer::singleShot(5ms, &loop, &QEventLoop::quit);
        loop.exec();
    }
    return true;
}

QJsonObject json(const char *text)
{
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(text, &error);
    EXPECT_EQ(error.error, QJsonParseError::NoError)
        << error.errorString().toStdString();
    return document.object();
}

QJsonObject jsonEmote(const QString &name, bool zeroWidth = false)
{
    return {
        {u"name"_s, name},
        {u"zero_width"_s, zeroWidth},
        {u"emote"_s,
         QJsonObject{
             {u"id"_s, u"id-"_s + name},
             {u"name"_s, name},
             {u"files"_s, QJsonArray{QJsonObject{
                              {u"format"_s, u"webp"_s},
                              {u"scale"_s, 1},
                              {u"width"_s, 32},
                              {u"height"_s, 32},
                              {u"url"_s, QString(u"https://cdn.cyex.tv/e/" +
                                                 name + u"/1x.webp")},
                          }}},
         }},
    };
}

QJsonObject jsonSet(const QString &id, const QJsonArray &emotes)
{
    return {
        {u"id"_s, id},
        {u"name"_s, QString(u"Set " + id)},
        {u"emotes"_s, emotes},
    };
}

EmoteSet makeSet(const QString &id, const QStringList &names)
{
    QJsonArray emotes;
    for (const auto &name : names)
    {
        emotes.append(jsonEmote(name, name.endsWith(u"0w")));
    }
    return parseEmoteSet(jsonSet(id, emotes), u"Channel"_s);
}

/// The emotes and words of a message, e.g. `hi KEKW[Wide] A/B`
QStringList describe(const Message &message)
{
    const auto describeEmote = [](const EmotePtr &emote) {
        const auto modifiers = describeModifiers(emote->cyexTvModifiers);
        return modifiers.isEmpty()
                   ? emote->name.string
                   : QString(emote->name.string + u'[' + modifiers + u']');
    };

    QStringList result;
    for (const auto &element : message.elements)
    {
        if (const auto *emote =
                dynamic_cast<const EmoteElement *>(element.get()))
        {
            result.append(u"emote:" + describeEmote(emote->getEmote()));
        }
        else if (const auto *layered =
                     dynamic_cast<const LayeredEmoteElement *>(element.get()))
        {
            QStringList layers;
            for (const auto &layer : layered->getEmotes())
            {
                layers.append(describeEmote(layer.ptr));
            }
            result.append(u"emote:" + layers.join(u'/'));
        }
        else if (const auto *text =
                     dynamic_cast<const TextElement *>(element.get());
                 text && text->getFlags().has(MessageElementFlag::Text))
        {
            result.append(text->words());
        }
    }
    return result;
}

class CyexTvMessages : public ::testing::Test
{
protected:
    CyexTvMessages()
        : channel(std::make_shared<TwitchChannel>(u"pajlada"_s))
    {
        TwitchChannelTestAccess::setRoomId(*this->channel, CHANNEL.id);
        this->app.cyexTv.joinChannel(CHANNEL, this->channel);
        this->load({});
    }

    void load(const ChannelInfo &info)
    {
        this->app.cyexTv.setChannel(
            CHANNEL, info,
            makeSet(u"1"_s, {u"KEKW"_s, u"catJAM"_s, u"Hat0w"_s}), false);
    }

    MessagePtr parse(const QString &text)
    {
        const auto raw = u"@tmi-sent-ts=1726662938032;"
                         "id=87af876f-5591-4a63-924f-46f465ecd3c4;"
                         "room-id=11148817;user-id=129546453;"
                         "display-name=nerixyz;badges=;color=#FF0000;emotes= "
                         ":nerixyz!nerixyz@nerixyz.tmi.twitch.tv PRIVMSG "
                         "#pajlada :"_s +
                         text;
        const std::unique_ptr<Communi::IrcMessage> message(
            Communi::IrcMessage::fromData(raw.toUtf8(), nullptr));
        VectorMessageSink sink;
        IrcMessageHandler::parseMessageInto(message.get(), sink,
                                            this->channel.get());
        EXPECT_EQ(sink.messages().size(), 1);
        return sink.messages().empty() ? nullptr : sink.messages().front();
    }

    QStringList show(const QString &text)
    {
        const auto message = this->parse(text);
        return message ? describe(*message) : QStringList{};
    }

    MockApplication app;
    std::shared_ptr<TwitchChannel> channel;
};

}  // namespace

// Parsing

TEST(CyexTvData, ModifiedNames)
{
    const auto parse = [](const QString &word) {
        const auto result = parseModifiedName(word);
        return result ? QString(result->base + u": " +
                                describeModifiers(result->modifiers))
                      : u"-"_s;
    };
    EXPECT_EQ(parse(u"KEKW+w"_s), u"KEKW: Wide"_s);
    EXPECT_EQ(parse(u"catJAM+f+rb"_s), u"catJAM: Flip, Rainbow"_s);
    EXPECT_EQ(parse(u"KEKW+w+w"_s), u"KEKW: Wide"_s);
    EXPECT_EQ(parse(u"KEKW+w+f+g"_s), u"KEKW: Wide, Flip, Ghost"_s);
    EXPECT_EQ(parse(u"KEKW+w+w+f+g"_s), u"KEKW: Wide, Flip, Ghost"_s);
    for (const auto &info : modifierTable())
    {
        const auto word = u"a+"_s + info.code;
        EXPECT_EQ(parse(word), u"a: "_s + info.name);
    }
    for (const auto &word :
         {u"KEKW"_s, u"KEKW+"_s, u"KEKW+w+f+g+s"_s, u"KEKW+W"_s, u"KEKW+x"_s,
          u"+w"_s, u"a++w"_s, u"KEKW+w+"_s, u"+"_s, u""_s})
    {
        EXPECT_EQ(parse(word), u"-"_s) << word;
    }
}

TEST(CyexTvData, AllowedModifiers)
{
    const Modifiers all{Modifier::Wide, Modifier::Spin, Modifier::Shake,
                        Modifier::Rainbow};
    EXPECT_EQ(allowedModifiers(all, ModifierMode::All), all);
    EXPECT_EQ(allowedModifiers(all, ModifierMode::Still),
              Modifiers{Modifier::Wide});
    EXPECT_EQ(allowedModifiers(all, ModifierMode::Off), Modifiers{});
}

TEST(CyexTvData, Colors)
{
    EXPECT_EQ(parseColor(u"#11223344"_s), QColor(0x11, 0x22, 0x33, 0x44));
    EXPECT_EQ(parseColor(u"#112233"_s), QColor(0x11, 0x22, 0x33));
    for (const auto &text : {u""_s, u"#123"_s, u"11223344"_s, u"#1122334g"_s})
    {
        EXPECT_EQ(parseColor(text), std::nullopt) << text;
    }
}

TEST(CyexTvData, OnlyLoadsFromTheCdn)
{
    EXPECT_TRUE(isCdnUrl(u"https://cdn.cyex.tv/a/b.webp"_s));
    for (const auto &url :
         {u"http://cdn.cyex.tv/a"_s, u"https://cyex.tv/a"_s,
          u"https://cdn.cyex.tv.example.com/a"_s,
          u"https://cdn.cyex.tv:8443/a"_s, u"https://a@cdn.cyex.tv/a"_s,
          u"file:///etc/passwd"_s, u""_s})
    {
        EXPECT_FALSE(isCdnUrl(url)) << url;
    }
}

TEST(CyexTvData, Channel)
{
    const auto unknown = parseChannel({});
    EXPECT_TRUE(unknown.setId.isEmpty());
    EXPECT_TRUE(unknown.allowPersonalEmotes);
    EXPECT_EQ(unknown.modifiers, ModifierMode::All);

    const auto channel = parseChannel(json(R"({
        "active_set_id": "5",
        "allow_personal_emotes": false,
        "modifiers": "still"
    })"));
    EXPECT_EQ(channel.setId, u"5"_s);
    EXPECT_FALSE(channel.allowPersonalEmotes);
    EXPECT_EQ(channel.modifiers, ModifierMode::Still);
    EXPECT_EQ(parseChannel(json(R"({"modifiers": "off"})")).modifiers,
              ModifierMode::Off);
    EXPECT_EQ(parseChannel(json(R"({"modifiers": "later"})")).modifiers,
              ModifierMode::All);
}

TEST(CyexTvData, EmoteSet)
{
    const auto set = parseEmoteSet(json(R"({
        "id": "1", "name": "Main", "emotes": [
            {"name": "Alias", "zero_width": false, "emote": {
                "id": "7", "name": "Original",
                "owner": {"display_name": "<b>me</b>"},
                "flags": {"zero_width": true},
                "files": [
                    {"format": "avif", "scale": 1, "width": 32, "height": 32,
                     "url": "https://cdn.cyex.tv/7/1x.avif"},
                    {"format": "webp", "scale": 2, "width": 96, "height": 64,
                     "url": "https://cdn.cyex.tv/7/2x.webp"},
                    {"format": "webp", "scale": 1, "width": 48, "height": 32,
                     "url": "https://cdn.cyex.tv/7/1x.webp"},
                    {"format": "webp", "scale": 4, "width": 192, "height": 128,
                     "url": "https://example.com/7/4x.webp"},
                    {"format": "webp", "scale": 3, "width": 144, "height": 96,
                     "is_static": true,
                     "url": "https://cdn.cyex.tv/7/3x_static.webp"}
                ]}},
            {"name": "NoFiles", "emote": {"id": "8", "files": []}},
            {"name": "", "emote": {"id": "9"}},
            5
        ]})"),
                                   u"Channel"_s);
    EXPECT_EQ(set.id, u"1"_s);
    EXPECT_EQ(set.name, u"Main"_s);
    ASSERT_EQ(set.emotes->size(), 1);

    const auto emote = set.emotes->at(EmoteName{u"Alias"_s});
    EXPECT_TRUE(emote->zeroWidth);
    EXPECT_EQ(emote->baseName, EmoteName{u"Original"_s});
    EXPECT_EQ(emote->homePage.string, u"https://cyex.tv/emotes/7"_s);
    EXPECT_FALSE(emote->tooltip.string.contains(u"<b>"_s));
    EXPECT_EQ(emote->images.getImage1()->url().string,
              u"https://cdn.cyex.tv/7/1x.webp"_s);
    EXPECT_EQ(emote->images.getImage2()->url().string,
              u"https://cdn.cyex.tv/7/2x.webp"_s);
    EXPECT_TRUE(emote->images.getImage3()->isEmpty());
}

TEST(CyexTvData, PersonalEmotes)
{
    const QJsonObject answer{
        {u"sets"_s, QJsonArray{QJsonObject{
                        {u"platform_user_id"_s, u"1"_s},
                        {u"set"_s, jsonSet(u"own"_s, {jsonEmote(u"Same"_s)})},
                    }}},
        {u"event_sets"_s,
         QJsonArray{
             jsonSet(u"new"_s, {jsonEmote(u"Same"_s), jsonEmote(u"Event"_s)})}},
        {u"event_holders"_s,
         QJsonArray{
             QJsonObject{{u"platform_user_id"_s, u"1"_s},
                         {u"set_ids"_s, QJsonArray{u"new"_s, u"gone"_s}}},
             QJsonObject{{u"platform_user_id"_s, u"2"_s},
                         {u"set_ids"_s, QJsonArray{u"new"_s}}},
         }},
    };
    const auto users = parsePersonalEmotes(answer);
    ASSERT_EQ(users.size(), 2);
    EXPECT_EQ(users.at(u"1"_s)->size(), 2);
    EXPECT_TRUE(users.at(u"1"_s)
                    ->at(EmoteName{u"Same"_s})
                    ->tooltip.string.contains(u"Personal"_s));
    EXPECT_TRUE(users.at(u"2"_s)
                    ->at(EmoteName{u"Same"_s})
                    ->tooltip.string.contains(u"Event"_s));
}

TEST(CyexTvData, Catalog)
{
    const auto catalog = parseCatalog(json(R"({
        "badges": [{"id": "b", "name": "Early", "image": {"files": [
            {"format": "webp", "scale": 1, "width": 18, "height": 18,
             "url": "https://cdn.cyex.tv/b/1x.webp"}]}}],
        "paints": [
            {"id": "solid", "name": "Solid", "kind": "solid",
             "color": "#ff0000ff"},
            {"id": "linear", "name": "Linear", "kind": "linear_gradient",
             "angle": 90, "stops": [{"at": 0, "color": "#ff0000ff"},
                                    {"at": 1, "color": "#0000ffff"}]},
            {"id": "radial", "name": "Radial", "kind": "radial_gradient",
             "shape": "circle", "stops": [{"at": 0, "color": "#ff0000ff"},
                                          {"at": 1, "color": "#0000ffff"}]},
            {"id": "image", "name": "Image", "kind": "image", "image": {
                "files": [{"format": "webp", "scale": 1,
                           "url": "https://cdn.cyex.tv/p/1x.webp"}]}},
            {"id": "broken", "name": "Broken", "kind": "linear_gradient",
             "stops": []}],
        "fonts": [{"id": "f", "url": "https://cdn.cyex.tv/f/font.woff2"},
                  {"id": "g", "url": "https://example.com/font.woff2"}]
    })"),
                                      true);
    EXPECT_EQ(catalog.badges.size(), 1);
    ASSERT_TRUE(catalog.badges.contains(u"b"_s));
    EXPECT_EQ(catalog.badges.at(u"b"_s)->tooltip.string, u"Early"_s);
    EXPECT_EQ(catalog.fonts.size(), 1);
    ASSERT_EQ(catalog.paints.size(), 4);
    EXPECT_FALSE(catalog.paints.contains(u"broken"_s));

    const auto colorAt = [&](const QString &id, QPointF point) {
        QImage image(100, 20, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        painter.fillRect(image.rect(), catalog.paints.at(id)->asBrush(
                                           Qt::white, image.rect()));
        painter.end();
        return image.pixelColor(point.toPoint());
    };
    EXPECT_EQ(colorAt(u"solid"_s, {50, 10}), QColor(Qt::red));
    EXPECT_GT(colorAt(u"linear"_s, {1, 10}).red(), 240);
    EXPECT_GT(colorAt(u"linear"_s, {98, 10}).blue(), 240);
    EXPECT_GT(colorAt(u"radial"_s, {50, 10}).red(), 240);
    EXPECT_GT(colorAt(u"radial"_s, {0, 0}).blue(), 240);
    EXPECT_GT(colorAt(u"radial"_s, {99, 19}).blue(), 240);
}

TEST(CyexTvData, Avatar)
{
    const auto users = json(R"({"users": [
        {"platform_user_id": "1", "custom": {
            "animated": true, "animated_preferred": true, "sizes": [
                {"size": 128,
                 "static_url": "https://cdn.cyex.tv/avatars/a/4x_static.webp",
                 "animated_url": "https://cdn.cyex.tv/avatars/a/4x.webp"},
                {"size": 256,
                 "static_url": "https://cdn.cyex.tv/avatars/a/8x_static.webp",
                 "animated_url": "https://cdn.cyex.tv/avatars/a/8x.webp"}]}},
        {"platform_user_id": "2", "custom": {
            "animated": true, "animated_preferred": false, "sizes": [
                {"size": 256,
                 "static_url": "https://cdn.cyex.tv/avatars/b/8x_static.webp",
                 "animated_url": "https://cdn.cyex.tv/avatars/b/8x.webp"}]}},
        {"platform_user_id": "3", "custom": {
            "animated": false, "animated_preferred": true, "sizes": [
                {"size": 256, "animated_url": null,
                 "static_url": "https://cdn.cyex.tv/avatars/c/8x.webp"}]}},
        {"platform_user_id": "4", "custom": null},
        {"platform_user_id": "5", "custom": {"sizes": []}},
        {"platform_user_id": "6", "custom": {"sizes": [
            {"size": 256, "static_url": "https://example.com/8x.webp"}]}}
    ]})");
    EXPECT_EQ(parseAvatar(users, u"1"_s),
              u"https://cdn.cyex.tv/avatars/a/8x.webp"_s);
    EXPECT_EQ(parseAvatar(users, u"2"_s),
              u"https://cdn.cyex.tv/avatars/b/8x_static.webp"_s);
    EXPECT_EQ(parseAvatar(users, u"3"_s),
              u"https://cdn.cyex.tv/avatars/c/8x.webp"_s);
    for (const auto &id : {u"4"_s, u"5"_s, u"6"_s, u"7"_s})
    {
        EXPECT_EQ(parseAvatar(users, id), QString{}) << id;
    }
}

TEST(CyexTvData, StillBadges)
{
    const auto data = json(R"({"badges": [
        {"id": "moving", "name": "Moving", "image": {"files": [
            {"format": "webp", "scale": 1, "width": 18, "height": 18,
             "url": "https://cdn.cyex.tv/a/1x.webp"},
            {"format": "webp", "scale": 1, "width": 18, "height": 18,
             "is_static": true,
             "url": "https://cdn.cyex.tv/a/1x_static.webp"}]}},
        {"id": "still", "name": "Still", "image": {"files": [
            {"format": "webp", "scale": 1, "width": 18, "height": 18,
             "url": "https://cdn.cyex.tv/b/1x.webp"}]}}
    ]})");
    const auto url = [&](const QString &id, bool animate) {
        const auto badge = parseCatalog(data, animate).badges.at(id);
        return badge->images.getImage1()->url().string;
    };
    EXPECT_EQ(url(u"moving"_s, true), u"https://cdn.cyex.tv/a/1x.webp");
    EXPECT_EQ(url(u"moving"_s, false), u"https://cdn.cyex.tv/a/1x_static.webp");
    EXPECT_EQ(url(u"still"_s, true), u"https://cdn.cyex.tv/b/1x.webp");
    EXPECT_EQ(url(u"still"_s, false), u"https://cdn.cyex.tv/b/1x.webp");
}

TEST(CyexTvData, SupportedNames)
{
    EXPECT_TRUE(supportsNameFont(u"forsen_123"));
    EXPECT_TRUE(supportsNameFont(u"forsen:"));
    for (const auto &name : {u""_s, u":"_s, u"a b"_s, u"\u5f20\u4e09"_s,
                             u"a::"_s, u"\u00e9"_s, u"name(login)"_s})
    {
        EXPECT_FALSE(supportsNameFont(name)) << name;
    }
}

TEST(CyexTvLookup, BatchesUsers)
{
    std::vector<std::vector<LookupUser>> batches;
    LookupQueue queue(
        [&](auto users, auto done) {
            batches.push_back(users);
            done(false, 0s);
        },
        nullptr);
    for (int i = 1; i <= 120; i++)
    {
        queue.add({{Platform::Twitch, QString::number(i)}, u"a"_s});
        queue.add({{Platform::Twitch, QString::number(i)}, u"a"_s});
    }
    queue.add({{Platform::Kick, u"1"_s}, u"a"_s});
    queue.add({{Platform::Twitch, u""_s}, u"a"_s});

    ASSERT_TRUE(waitFor([&] {
        return batches.size() == 3;
    }));
    EXPECT_EQ(batches[0].size(), 100);
    EXPECT_EQ(batches[1].size(), 20);
    ASSERT_EQ(batches[2].size(), 1);
    EXPECT_EQ(batches[2][0].key.platform, Platform::Kick);

    // Known users are only looked up again when that's asked for
    queue.add({{Platform::Twitch, u"1"_s}, u"a"_s});
    EXPECT_FALSE(waitFor(
        [&] {
            return batches.size() > 3;
        },
        700ms));
    queue.refresh({{Platform::Twitch, u"1"_s}, u"a"_s});
    EXPECT_TRUE(waitFor([&] {
        return batches.size() == 4;
    }));
}

TEST(CyexTvLookup, ClearDropsRetries)
{
    int batches = 0;
    LookupQueue::Done finish;
    LookupQueue queue(
        [&](auto /*users*/, auto done) {
            batches++;
            finish = done;
        },
        nullptr);
    queue.add({USER, u"a"_s});
    ASSERT_TRUE(waitFor([&] {
        return batches == 1;
    }));
    queue.clear();
    finish(true, 0s);

    // The failed batch is gone, so the next user doesn't wait for a retry
    queue.add({USER, u"a"_s});
    EXPECT_TRUE(waitFor(
        [&] {
            return batches == 2;
        },
        2s));
}

TEST(CyexTvLookup, RetryAfter)
{
    EXPECT_EQ(parseRetryAfter("5"), 5s);
    EXPECT_EQ(parseRetryAfter(" 7 "), 7s);
    EXPECT_EQ(parseRetryAfter("86400"), 5min);
    for (const auto *header :
         {"", "0", "-5", "soon", "1.5", "Wed, 21 Oct 2026 07:28:00 GMT",
          "99999999999999999999999"})
    {
        EXPECT_EQ(parseRetryAfter(header), 0s) << header;
    }
    for (int i = 0; i < 100; i++)
    {
        EXPECT_GE(spreadOut(5s), 5s);
        EXPECT_LE(spreadOut(5s), 7s);
    }
}

TEST(CyexTvLookup, WaitsAsLongAsTheServerWants)
{
    int batches = 0;
    LookupQueue::Done finish;
    LookupQueue queue(
        [&](auto /*users*/, auto done) {
            batches++;
            finish = done;
        },
        nullptr);
    queue.add({USER, u"a"_s});
    ASSERT_TRUE(waitFor([&] {
        return batches == 1;
    }));

    // It would try again after 5 to 7 seconds on its own. Someone new doesn't
    // change that, even if the failed batch is gone.
    queue.clear();
    finish(true, 8s);
    queue.add({USER, u"a"_s});
    EXPECT_FALSE(waitFor(
        [&] {
            return batches > 1;
        },
        7900ms));
    EXPECT_TRUE(waitFor([&] {
        return batches == 2;
    }));
}

// Messages

TEST_F(CyexTvMessages, Emotes)
{
    this->app.cyexTv.setGlobalEmotes(makeSet(u"2"_s, {u"(cyex)"_s}));

    EXPECT_EQ(this->show(u"hello KEKW (cyex) kekw"_s),
              (QStringList{u"hello"_s, u"emote:KEKW"_s, u"emote:(cyex)"_s,
                           u"kekw"_s}));
    EXPECT_EQ(this->show(u"KEKW Hat0w"_s), QStringList{u"emote:KEKW/Hat0w"_s});

    getSettings()->enableCyexTvChannelEmotes = false;
    EXPECT_EQ(this->show(u"KEKW (cyex)"_s),
              (QStringList{u"KEKW"_s, u"emote:(cyex)"_s}));
    getSettings()->enableCyexTvGlobalEmotes = false;
    EXPECT_EQ(this->show(u"KEKW (cyex)"_s),
              (QStringList{u"KEKW"_s, u"(cyex)"_s}));
}

TEST_F(CyexTvMessages, UsableEmotes)
{
    this->app.cyexTv.setGlobalEmotes(makeSet(u"2"_s, {u"(cyex)"_s}));
    const EmoteName channelEmote{u"KEKW"_s};
    const EmoteName globalEmote{u"(cyex)"_s};

    const auto inChannel = CyexTv::usableEmotes(this->channel.get());
    EXPECT_TRUE(inChannel.channel->contains(channelEmote));
    EXPECT_TRUE(inChannel.global->contains(globalEmote));

    const Channel whispers(u"/whispers"_s, Channel::Type::TwitchWhispers);
    const auto inWhispers = CyexTv::usableEmotes(&whispers);
    EXPECT_TRUE(inWhispers.channel->empty());
    EXPECT_TRUE(inWhispers.global->contains(globalEmote));

    const Channel other(u"other"_s, Channel::Type::Misc);
    EXPECT_TRUE(CyexTv::usableEmotes(&other).global->empty());
    EXPECT_TRUE(CyexTv::usableEmotes(nullptr).global->empty());
}

TEST_F(CyexTvMessages, PersonalEmotes)
{
    const std::vector<LookupUser> users{{USER, u"nerixyz"_s}};
    this->app.cyexTv.setPersonalEmotes(
        users, {{USER.id, makeSet(u"3"_s, {u"Mine"_s}).emotes}});
    EXPECT_EQ(this->show(u"Mine Mine+w"_s),
              (QStringList{u"emote:Mine"_s, u"emote:Mine+w[Wide]"_s}));

    this->load({.allowPersonalEmotes = false});
    EXPECT_EQ(this->show(u"Mine"_s), QStringList{u"Mine"_s});

    this->load({});
    getSettings()->enableCyexTvPersonalEmotes = false;
    EXPECT_EQ(this->show(u"Mine"_s), QStringList{u"Mine"_s});
    getSettings()->enableCyexTvPersonalEmotes = true;

    this->app.cyexTv.setPersonalEmotes(users, {});
    EXPECT_EQ(this->show(u"Mine"_s), QStringList{u"Mine"_s});
}

TEST_F(CyexTvMessages, LatePersonalEmotes)
{
    // The emotes arrive after the chatter's first message was shown
    this->channel->addMessage(this->parse(u"hi Mine KEKW+w Mine+f Mine+o"_s),
                              MessageContext::Original);
    this->app.cyexTv.setPersonalEmotes(
        std::vector<LookupUser>{{USER, u"nerixyz"_s}},
        {{USER.id, makeSet(u"3"_s, {u"Mine"_s}).emotes}});
    ASSERT_NE(this->channel->getLastMessage(), nullptr);
    EXPECT_EQ(describe(*this->channel->getLastMessage()),
              (QStringList{u"hi"_s, u"emote:Mine"_s, u"emote:KEKW+w[Wide]"_s,
                           u"emote:Mine+f[Flip]/Mine+o[Over]"_s}));
}

TEST_F(CyexTvMessages, Modifiers)
{
    EXPECT_EQ(this->show(u"KEKW+w"_s), QStringList{u"emote:KEKW+w[Wide]"_s});
    EXPECT_EQ(this->show(u"KEKW catJAM+o"_s),
              QStringList{u"emote:KEKW/catJAM+o[Over]"_s});
    EXPECT_EQ(this->show(u"KEKW+w catJAM+o+f Hat0w+s"_s),
              QStringList{u"emote:KEKW+w[Wide]/catJAM+o+f[Flip, Over]/"
                          "Hat0w+s[Spin]"_s});
    // Nothing to put it on
    EXPECT_EQ(this->show(u"hello catJAM+o"_s),
              (QStringList{u"hello"_s, u"emote:catJAM+o"_s}));
    EXPECT_EQ(this->show(u"catJAM+o"_s), QStringList{u"emote:catJAM+o"_s});
    for (const auto &word : {u"KEKW+x"_s, u"KEKW+"_s, u"KEKW+w+f+g+s"_s,
                             u"notAnEmote+w"_s, u"+w"_s, u"1+1"_s})
    {
        EXPECT_EQ(this->show(word), QStringList{word});
    }
}

TEST_F(CyexTvMessages, ModifiersOnOtherEmotes)
{
    auto emote = std::make_shared<Emote>();
    emote->name = {u"Other"_s};
    auto emotes = std::make_shared<EmoteMap>();
    emotes->emplace(emote->name, emote);
    this->channel->setSeventvEmotes(emotes);
    EXPECT_EQ(this->show(u"Other+w"_s), QStringList{u"emote:Other+w[Wide]"_s});
}

TEST_F(CyexTvMessages, GifsStayGifs)
{
    MessageBuilder builder;
    const auto gif = std::make_shared<const Emote>(Emote{.name = {u"gif"_s}});
    builder.emplace<EmoteElement>(gif, MessageElementFlag::EmoteImage,
                                  MessageColor::Text, false, 0.0, true);
    const auto over = std::make_shared<const Emote>(Emote{.name = {u"a"_s}});
    builder.appendCyexTvEmote(over, u"a+o"_s, Modifier::Over);
    EXPECT_EQ(describe(*builder.release()),
              (QStringList{u"emote:gif"_s, u"emote:a+o"_s}));
}

TEST_F(CyexTvMessages, RecordsModifiedTwitchEmotes)
{
    // Twitch doesn't list these in the message's tags
    const auto record = [&](const QString &name) {
        MessageBuilder builder;
        builder.emplace<EmoteElement>(
            std::make_shared<const Emote>(Emote{
                .name = {name},
                .images = ImageSet{Image::fromUrl(
                    {u"https://static-cdn.jtvnw.net/emoticons/v2/25/1.0"_s})},
            }),
            MessageElementFlag::Emote);
        builder->messageText = name;
        return recording::normalizeTwitch(*this->channel, *builder.release(),
                                          name, {})["spans"_L1]
            .toArray()
            .size();
    };
    EXPECT_EQ(record(u"Kappa+w"_s), 1);
    EXPECT_EQ(record(u"Kappa"_s), 0);
}

TEST_F(CyexTvMessages, PreferredEmotes)
{
    const auto sevenTV = [](const QString &name) {
        auto emotes = std::make_shared<EmoteMap>();
        emotes->emplace(EmoteName{name}, std::make_shared<Emote>(Emote{
                                             .name = {name},
                                             .homePage = {u"https://7tv.app"_s},
                                         }));
        return emotes;
    };
    const auto isFromSevenTV = [&](const QString &word) {
        const auto message = this->parse(word);
        for (const auto &element : message->elements)
        {
            if (const auto *emote =
                    dynamic_cast<const EmoteElement *>(element.get()))
            {
                return emote->getEmote()->homePage.string == u"https://7tv.app";
            }
        }
        ADD_FAILURE() << word << " isn't an emote";
        return false;
    };
    this->app.cyexTv.setGlobalEmotes(
        makeSet(u"2"_s, {u"Both"_s, u"Channel"_s}));
    this->app.seventvEmotes.setGlobalEmotes(sevenTV(u"Both"_s));
    this->channel->setSeventvEmotes(sevenTV(u"KEKW"_s));

    auto &preferred = getSettings()->preferredPlatform;
    EXPECT_TRUE(isFromSevenTV(u"KEKW"_s));
    EXPECT_TRUE(isFromSevenTV(u"Both"_s));
    preferred = u"cyex.tv"_s;
    EXPECT_FALSE(isFromSevenTV(u"KEKW"_s));
    EXPECT_FALSE(isFromSevenTV(u"Both"_s));
    // The other one is still used if the preferred one doesn't have the emote,
    // and channel emotes still win over global ones
    this->channel->setSeventvEmotes(sevenTV(u"Channel"_s));
    EXPECT_TRUE(isFromSevenTV(u"Channel"_s));
    getSettings()->enableCyexTvGlobalEmotes = false;
    EXPECT_TRUE(isFromSevenTV(u"Both"_s));
}

TEST_F(CyexTvMessages, AtMostEightModifiedEmotes)
{
    const auto shown = this->show(QStringList(10, u"KEKW+w"_s).join(u' '));
    ASSERT_EQ(shown.size(), 10);
    EXPECT_EQ(shown.count(u"emote:KEKW+w[Wide]"_s), 8);
    EXPECT_EQ(shown[7], u"emote:KEKW+w[Wide]"_s);
    EXPECT_EQ(shown[8], u"emote:KEKW+w"_s);
}

TEST_F(CyexTvMessages, ModifiersAreLimitedByTheChannel)
{
    this->load({.modifiers = ModifierMode::Still});
    EXPECT_EQ(this->show(u"KEKW+w+s KEKW+s"_s),
              (QStringList{u"emote:KEKW+w+s[Wide]"_s, u"emote:KEKW+s"_s}));
    this->load({.modifiers = ModifierMode::Off});
    EXPECT_EQ(this->show(u"KEKW+w KEKW"_s),
              (QStringList{u"KEKW+w"_s, u"emote:KEKW"_s}));
    this->load({});
    getSettings()->enableCyexTvModifiers = false;
    EXPECT_EQ(this->show(u"KEKW+w KEKW"_s),
              (QStringList{u"KEKW+w"_s, u"emote:KEKW"_s}));
}

TEST_F(CyexTvMessages, Kick)
{
    auto kick = std::make_shared<KickChannel>(u"pajlada"_s);
    const PlatformId id{Platform::Kick, QString::number(kick->userID())};
    this->app.cyexTv.joinChannel(id, kick);
    this->app.cyexTv.setChannel(id, {}, makeSet(u"1"_s, {u"KEKW"_s}), false);
    this->app.cyexTv.setPersonalEmotes(
        std::vector<LookupUser>{{{Platform::Kick, u"5"_s}, u"nerixyz"_s}},
        {{u"5"_s, makeSet(u"3"_s, {u"Mine"_s}).emotes}});

    const auto value = boost::json::parse(R"({
        "id": "1", "type": "message", "created_at": "2026-01-01T00:00:00Z",
        "content": "hi KEKW+w Mine+o [emote:37226:KEKLEO]+f KEKW+x",
        "sender": {"id": 5, "username": "nerixyz",
                   "identity": {"color": "#ff0000", "badges": []}}
    })");
    const auto message = KickMessageBuilder::makeChatMessage(
                             kick.get(), BoostJsonValue(value).toObject())
                             .first;
    EXPECT_EQ(describe(*message),
              (QStringList{u"hi"_s, u"emote:KEKW+w[Wide]/Mine+o[Over]"_s,
                           u"emote:KEKLEO+f[Flip]"_s, u"KEKW+x"_s}));
    this->app.cyexTv.leaveChannel(id);
}

// Cosmetics

TEST_F(CyexTvMessages, Badge)
{
    const auto badges = [](const MessagePtr &message) {
        return std::ranges::count_if(
            message->elements, [](const auto &element) {
                return dynamic_cast<CyexTvBadgeElement *>(element.get()) !=
                       nullptr;
            });
    };
    // What the user shows is known later, so the element is always there
    const auto message = this->parse(u"hi"_s);
    EXPECT_EQ(badges(message), 1);
    EXPECT_FALSE(message->toJson().isEmpty());

    const auto badge = std::make_shared<const Emote>(Emote{
        .name = {u"cyextv:Early"_s},
        .images = ImageSet(Image::fromResourcePixmap(QPixmap(18, 18), 1)),
        .id = {u"b"_s},
    });
    const auto width = [&] {
        MessageLayoutContainer container;
        MessageColors colors;
        const MessageLayoutContext context{
            .messageColors = colors,
            .flags = MessageElementFlag::BadgeCyexTv,
            .width = 500,
            .scale = 1,
            .imageScale = 1,
            .selectedChannel = nullptr,
            .message = *message,
        };
        container.beginLayout(500, 1, 1, 1, 1, false, {});
        for (const auto &element : message->elements)
        {
            if (element->getFlags().has(MessageElementFlag::BadgeCyexTv))
            {
                element->addToContainer(container, context);
            }
        }
        container.endLayout();
        return container.getWidth();
    };
    EXPECT_EQ(this->app.cyexTv.badge(USER), nullptr);

    Catalog catalog;
    catalog.badges.emplace(u"b"_s, badge);
    this->app.cyexTv.setCatalog(catalog);
    const std::vector<LookupUser> users{{USER, u"nerixyz"_s}};
    int changes = 0;
    pajlada::Signals::ScopedConnection connection(
        this->app.cyexTv.cosmeticsChanged.connect([&] {
            changes++;
        }));
    this->app.cyexTv.setUserCosmetics(users, {{USER.id, {.badgeId = u"b"_s}}});
    EXPECT_EQ(changes, 1);
    this->app.cyexTv.setUserCosmetics(users, {{USER.id, {.badgeId = u"b"_s}}});
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(this->app.cyexTv.badge(USER), badge);
    EXPECT_GE(width(), 18);

    getSettings()->showBadgesCyexTv = false;
    EXPECT_EQ(this->app.cyexTv.badge(USER), nullptr);
    EXPECT_EQ(badges(this->parse(u"hi"_s)), 0);
    getSettings()->showBadgesCyexTv = true;

    this->app.cyexTv.setUserCosmetics(users, {});
    EXPECT_EQ(changes, 2);
    EXPECT_EQ(this->app.cyexTv.badge(USER), nullptr);
}

TEST_F(CyexTvMessages, Paint)
{
    const auto paint = std::make_shared<CyexTvPaint>(
        u"Red"_s, u"p"_s, QColor(Qt::red), std::vector<PaintDropShadow>{});
    Catalog catalog;
    catalog.paints.emplace(u"p"_s, paint);
    this->app.cyexTv.setCatalog(catalog);
    this->app.cyexTv.setUserCosmetics(
        std::vector<LookupUser>{{USER, u"nerixyz"_s}},
        {{USER.id, {.paintId = u"p"_s}}});

    EXPECT_EQ(getNamePaint(u"Nerixyz"_s, false), paint);
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, true), nullptr);
    EXPECT_EQ(getNamePaint(u"someone"_s, false), nullptr);

    getSettings()->displaySevenTVPaints = false;
    EXPECT_TRUE(namePaintsEnabled());
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), paint);
    getSettings()->displayCyexTvPaints = false;
    EXPECT_FALSE(namePaintsEnabled());
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), nullptr);
}

TEST_F(CyexTvMessages, PreferredPaint)
{
    const auto paint = std::make_shared<CyexTvPaint>(
        u"Red"_s, u"p"_s, QColor(Qt::red), std::vector<PaintDropShadow>{});
    Catalog catalog;
    catalog.paints.emplace(u"p"_s, paint);
    this->app.cyexTv.setCatalog(catalog);
    this->app.cyexTv.setUserCosmetics(
        std::vector<LookupUser>{{USER, u"nerixyz"_s}},
        {{USER.id, {.paintId = u"p"_s}}});

    const auto id = u"0123456789abcdef01234567"_s;
    this->app.seventvPaints.addPaint({
        {u"id"_s, id},
        {u"name"_s, u"Blue"_s},
        {u"function"_s, u"LINEAR_GRADIENT"_s},
    });
    const std::vector<seventv::eventapi::User> users{
        seventv::eventapi::TwitchUser(
            QJsonObject{{u"id"_s, USER.id}, {u"username"_s, u"nerixyz"_s}}),
        seventv::eventapi::TwitchUser(
            QJsonObject{{u"id"_s, u"1"_s}, {u"username"_s, u"other"_s}}),
    };
    this->app.seventvPaints.assignPaintToUsers(id, users);
    const auto sevenTV = this->app.seventvPaints.getPaintByID(id);
    ASSERT_NE(sevenTV, nullptr);

    auto &preferred = getSettings()->preferredPlatform;
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), sevenTV);
    preferred = u"cyex.tv"_s;
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), paint);
    // The other one is still used if there's nothing from the preferred one
    EXPECT_EQ(getNamePaint(u"other"_s, false), sevenTV);
    getSettings()->displayCyexTvPaints = false;
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), sevenTV);

    getSettings()->displayCyexTvPaints = true;
    preferred = u"7tv"_s;
    getSettings()->displaySevenTVPaints = false;
    EXPECT_EQ(getNamePaint(u"nerixyz"_s, false), paint);
}

TEST_F(CyexTvMessages, NameFont)
{
    if (QGuiApplication::platformName() == u"minimal")
    {
        GTEST_SKIP() << "This platform doesn't have application fonts";
    }
#ifdef Q_OS_WIN
    // Name fonts are WOFF2, which has to be unpacked on Windows
    EXPECT_TRUE(unpackFont("not a font").isEmpty());
    NameFonts broken([] {}, nullptr);
    EXPECT_FALSE(broken.load(u"https://cdn.cyex.tv/f/a.woff2"_s, "nonsense"));
#endif
    EXPECT_FALSE(matchesUrlHash("abc", u"https://cdn.cyex.tv/f/00/a.woff2"_s));
    EXPECT_TRUE(matchesUrlHash(
        "abc", u"https://cdn.cyex.tv/f/ba7816bf8f01cfea414140de5dae2223b00361a3"
               "96177a9cb410ff61f20015ad/a.woff2"_s));
}

// Drawing

namespace {

QImage draw(const Modifiers &modifiers, QSize canvas = {128, 64})
{
    // Red on the left and blue on the right, with a green strip at the top
    QPixmap source(32, 32);
    source.fill(Qt::red);
    {
        QPainter painter(&source);
        painter.fillRect(16, 0, 16, 32, Qt::blue);
        painter.fillRect(0, 0, 32, 8, Qt::green);
    }
    const auto image = Image::fromResourcePixmap(source, 1);
    const auto emote = std::make_shared<const Emote>(Emote{
        .name = {u"a"_s},
        .images = ImageSet(image),
    });
    LayeredEmoteElement element({{emote, MessageElementFlag::Emote}},
                                MessageElementFlag::Emote);
    const auto size = modifiedSize(image->size(), modifiers);
    LayeredImageLayoutElement layout(element, {image}, {size}, size, 0,
                                     {modifiers});
    MessageLayoutElement &base = layout;
    base.setPosition({0, 0});

    QImage result(canvas, QImage::Format_ARGB32_Premultiplied);
    result.fill(Qt::transparent);
    QPainter painter(&result);
    base.paint(painter, {});
    base.paintAnimated(painter, 0, nullptr);
    return result;
}

}  // namespace

TEST_F(CyexTvMessages, DrawStillModifiers)
{
    const auto plain = draw({});
    EXPECT_EQ(plain.pixelColor(4, 20), QColor(Qt::red));
    EXPECT_EQ(plain.pixelColor(28, 20), QColor(Qt::blue));
    EXPECT_EQ(plain.pixelColor(28, 2), QColor(Qt::green));

    const auto flipped = draw(Modifier::FlipX);
    EXPECT_EQ(flipped.pixelColor(4, 20), QColor(Qt::blue));
    EXPECT_EQ(flipped.pixelColor(28, 20), QColor(Qt::red));

    const auto upsideDown = draw(Modifier::FlipY);
    EXPECT_EQ(upsideDown.pixelColor(4, 2), QColor(Qt::red));
    EXPECT_EQ(upsideDown.pixelColor(4, 30), QColor(Qt::green));

    const auto wide = draw(Modifier::Wide);
    EXPECT_EQ(wide.pixelColor(60, 20), QColor(Qt::blue));
    EXPECT_EQ(wide.pixelColor(66, 20).alpha(), 0);

    const auto tall = draw(Modifier::Tall);
    EXPECT_EQ(tall.pixelColor(4, 48), QColor(Qt::red));

    const auto small = draw(Modifier::Small);
    EXPECT_GT(small.pixelColor(4, 14).alpha(), 0);
    EXPECT_EQ(small.pixelColor(24, 14).alpha(), 0);

    const auto ghost = draw(Modifier::Ghost);
    EXPECT_NEAR(ghost.pixelColor(4, 20).alpha(), 128, 2);
}

TEST_F(CyexTvMessages, DrawMovingModifiers)
{
    // Whatever the time is, they're drawn by paintAnimated()
    for (const auto modifier :
         {Modifier::Spin, Modifier::Shake, Modifier::Rainbow})
    {
        EXPECT_GT(draw(modifier).pixelColor(16, 16).alpha(), 0);
    }
    getSettings()->animateEmotes = false;
    EXPECT_EQ(draw(Modifier::Spin), draw({}));
    EXPECT_EQ(draw(Modifier::Shake), draw({}));
    EXPECT_EQ(draw(Modifier::Rainbow), draw({}));
}

// Requests

TEST(CyexTvRequests, LoadsAndUpdatesAChannel)
{
    FakeApi api;
    api.answers[u"/channels/twitch/11148817"_s] =
        json(R"({"active_set_id": "1", "modifiers": "still"})");
    api.answers[u"/sets/1"_s] = jsonSet(u"1"_s, {jsonEmote(u"One"_s)});
    MockApplication app(api.endpoints());
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);

    app.cyexTv.joinChannel(CHANNEL, channel);
    app.cyexTv.joinChannel(CHANNEL, channel);
    ASSERT_TRUE(waitFor([&] {
        return app.cyexTv.channelEmote(CHANNEL, {u"One"_s}) != nullptr;
    }));
    EXPECT_EQ(api.count(u"/channels/twitch/11148817"_s), 1);
    EXPECT_EQ(channel->countMessages(), 0);
    EXPECT_FALSE(app.cyexTv.parseModifiedName(CHANNEL, u"One+s"_s)
                     ->modifiers.has(Modifier::Spin));

    // Several events in a row load the channel once
    api.answers[u"/sets/1"_s] = jsonSet(u"1"_s, {jsonEmote(u"Two"_s)});
    for (int i = 0; i < 5; i++)
    {
        app.cyexTv.handleEvent(u"set.emote_added"_s,
                               {{u"topic"_s, u"channel:twitch:11148817"_s}});
    }
    ASSERT_TRUE(waitFor([&] {
        return app.cyexTv.channelEmote(CHANNEL, {u"Two"_s}) != nullptr;
    }));
    EXPECT_EQ(app.cyexTv.channelEmote(CHANNEL, {u"One"_s}), nullptr);
    EXPECT_EQ(api.count(u"/channels/twitch/11148817"_s), 2);
    EXPECT_EQ(channel->countMessages(), 2);

    // Reloading by hand always answers
    app.cyexTv.reloadChannel(CHANNEL);
    ASSERT_TRUE(waitFor([&] {
        return channel->countMessages() == 3;
    }));
    EXPECT_EQ(channel->getLastMessage()->messageText,
              u"cyex.tv channel emotes reloaded.");

    app.cyexTv.leaveChannel(CHANNEL);
    EXPECT_NE(app.cyexTv.channelEmote(CHANNEL, {u"Two"_s}), nullptr);
    app.cyexTv.leaveChannel(CHANNEL);
    EXPECT_EQ(app.cyexTv.channelEmote(CHANNEL, {u"Two"_s}), nullptr);
}

TEST(CyexTvRequests, UpdatesAllChannelsWithTheSet)
{
    const PlatformId kick{Platform::Kick, u"5"_s};
    FakeApi api;
    for (const auto &path :
         {u"/channels/twitch/11148817"_s, u"/channels/kick/5"_s})
    {
        api.answers[path] = json(R"({"active_set_id": "1"})");
    }
    api.answers[u"/sets/1"_s] = jsonSet(u"1"_s, {jsonEmote(u"One"_s)});
    MockApplication app(api.endpoints());
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);
    const auto bothHave = [&](const QString &name) {
        return app.cyexTv.channelEmote(CHANNEL, {name}) != nullptr &&
               app.cyexTv.channelEmote(kick, {name}) != nullptr;
    };
    app.cyexTv.joinChannel(CHANNEL, channel);
    app.cyexTv.joinChannel(kick, channel);
    ASSERT_TRUE(waitFor([&] {
        return bothHave(u"One"_s);
    }));

    // The event only names one of them
    api.answers[u"/sets/1"_s] = jsonSet(u"1"_s, {jsonEmote(u"Two"_s)});
    app.cyexTv.handleEvent(u"set.emote_added"_s,
                           {{u"topic"_s, u"channel:twitch:11148817"_s},
                            {u"set_id"_s, u"1"_s}});
    EXPECT_TRUE(waitFor([&] {
        return bothHave(u"Two"_s);
    }));
}

TEST(CyexTvRequests, FollowsChatters)
{
    FakeApi api;
    const auto path = u"/cosmetics/users?platform=twitch&ids="_s + USER.id;
    const auto setBadge = [&](const QString &id) {
        api.answers[path] = {
            {u"users"_s,
             QJsonArray{QJsonObject{{u"platform_user_id"_s, USER.id},
                                    {u"badge_id"_s, id}}}},
        };
    };
    setBadge(u"1"_s);
    MockApplication app(api.endpoints());
    Catalog catalog;
    for (const auto &id : {u"1"_s, u"2"_s})
    {
        catalog.badges.emplace(
            id, std::make_shared<const Emote>(Emote{.id = {id}}));
    }
    app.cyexTv.setCatalog(catalog);
    const auto hasBadge = [&](const QString &id) {
        const auto badge = app.cyexTv.badge(USER);
        return badge && badge->id.string == id;
    };

    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    ASSERT_TRUE(waitFor([&] {
        return hasBadge(u"1"_s);
    }));

    // Another message isn't a reason to look them up again, an event is
    setBadge(u"2"_s);
    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    app.cyexTv.handleEvent(u"user.cosmetics_updated"_s,
                           {{u"topic"_s, u"user:twitch:1"_s}});
    EXPECT_FALSE(waitFor(
        [&] {
            return api.count(path) > 1;
        },
        1s));
    app.cyexTv.handleEvent(u"user.cosmetics_updated"_s,
                           {{u"topic"_s, u"user:twitch:" + USER.id}});
    EXPECT_TRUE(waitFor([&] {
        return hasBadge(u"2"_s);
    }));
}

TEST(CyexTvRequests, ShowsWhatAnEventSays)
{
    FakeApi api;
    const auto path = u"/cosmetics/users?platform=twitch&ids="_s + USER.id;
    api.answers[path] = {
        {u"users"_s, QJsonArray{QJsonObject{{u"platform_user_id"_s, USER.id},
                                            {u"badge_id"_s, u"1"_s}}}},
    };
    api.answers[u"/cosmetics"_s] = {{u"badges"_s, QJsonArray{}}};
    MockApplication app(api.endpoints());
    Catalog catalog;
    for (const auto &id : {u"1"_s, u"2"_s})
    {
        catalog.badges.emplace(
            id, std::make_shared<const Emote>(Emote{.id = {id}}));
    }
    app.cyexTv.setCatalog(catalog);
    const auto badge = [&] {
        const auto emote = app.cyexTv.badge(USER);
        return emote ? emote->id.string : QString{};
    };
    const auto change = [&](const QJsonValue &badgeId) {
        app.cyexTv.handleEvent(u"user.cosmetics_updated"_s,
                               {{u"topic"_s, u"user:twitch:" + USER.id},
                                {u"badge_id"_s, badgeId},
                                {u"paint_id"_s, QJsonValue::Null},
                                {u"font_id"_s, QJsonValue::Null}});
    };

    // The answer was already on its way when the event came
    api.held.insert(path);
    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    ASSERT_TRUE(waitFor([&] {
        return api.count(path) == 1;
    }));
    change(u"2"_s);
    EXPECT_EQ(badge(), u"2");
    api.answerHeld();
    EXPECT_FALSE(waitFor(
        [&] {
            return badge() != u"2";
        },
        700ms));

    change(u"1"_s);
    EXPECT_EQ(badge(), u"1");
    change(QJsonValue::Null);
    EXPECT_EQ(badge(), QString{});
    EXPECT_FALSE(waitFor(
        [&] {
            return api.count(path) > 1 || api.count(u"/cosmetics"_s) > 0;
        },
        700ms));

    // The catalog is only loaded once for something it doesn't have
    const auto loads = [&] {
        return api.count(u"/cosmetics"_s);
    };
    change(u"3"_s);
    EXPECT_TRUE(waitFor([&] {
        return loads() == 1;
    }));
    change(u"3"_s);
    EXPECT_FALSE(waitFor(
        [&] {
            return loads() > 1;
        },
        3500ms));
    EXPECT_EQ(api.count(path), 1);
}

TEST(CyexTvRequests, WaitsWhenTheServerIsBusy)
{
    FakeApi api;
    const auto path = u"/cosmetics/users?platform=twitch&ids="_s + USER.id;
    const auto personal = u"/personal-sets/lookup"_s;
    MockApplication app(api.endpoints());
    Catalog catalog;
    catalog.badges.emplace(
        u"1"_s, std::make_shared<const Emote>(Emote{.id = {u"1"_s}}));
    app.cyexTv.setCatalog(catalog);
    const LookupUser user{USER, u"nerixyz"_s};
    app.cyexTv.setUserCosmetics(std::span(&user, 1),
                                {{USER.id, {.badgeId = u"1"_s}}});

    api.errors[path] = "503 Service Unavailable\r\nRetry-After: 8";
    api.errors[personal] = "429 Too Many Requests\r\nRetry-After: 8";
    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    ASSERT_TRUE(waitFor([&] {
        return api.count(path) == 1 && api.count(personal) == 1;
    }));
    EXPECT_FALSE(waitFor(
        [&] {
            return api.count(path) > 1 || api.count(personal) > 1;
        },
        7900ms));
    EXPECT_NE(app.cyexTv.badge(USER), nullptr);
    EXPECT_TRUE(waitFor([&] {
        return api.count(path) == 2 && api.count(personal) == 2;
    }));
}

TEST(CyexTvRequests, TriesABusyAvatarAgain)
{
    FakeApi api;
    const auto path = u"/avatars/users?platform=twitch&ids=129546453"_s;
    api.answers[path] = json(R"({"users": [{"platform_user_id": "129546453",
        "custom": {"sizes": [{"static_url":
            "https://cdn.cyex.tv/avatars/a/8x.webp"}]}}]})");
    api.errors[path] = "503 Service Unavailable\r\nRetry-After: 1";
    MockApplication app(api.endpoints());
    QStringList urls;
    app.cyexTv.loadAvatar(USER, [&](const QString &url) {
        urls.append(url);
    });
    // Another avatar can be shown in the meantime
    ASSERT_TRUE(waitFor([&] {
        return urls.size() == 1;
    }));
    EXPECT_EQ(urls[0], QString{});
    EXPECT_EQ(api.count(path), 1);

    api.errors.clear();
    EXPECT_TRUE(waitFor([&] {
        return urls.size() == 2;
    }));
    EXPECT_EQ(urls.last(), u"https://cdn.cyex.tv/avatars/a/8x.webp");
}

TEST(CyexTvRequests, FollowsBeforeLookingUp)
{
    FakeApi api;
    FakeEvents events;
    auto endpoints = api.endpoints();
    endpoints.events = events.url();
    MockApplication app(endpoints);

    for (const auto &id : {u"1"_s, u"2"_s, u"3"_s})
    {
        const auto path = u"/cosmetics/users?platform=twitch&ids="_s + id;
        std::optional<int> lookupsBefore;
        events.onFrame = [&](const auto &frame) {
            if (frame.op == u"subscribe" &&
                frame.topics.contains(u"user:twitch:" + id))
            {
                lookupsBefore = api.count(path);
            }
        };
        app.cyexTv.userSeen(CHANNEL, {Platform::Twitch, id}, u"a"_s);
        ASSERT_TRUE(waitFor([&] {
            return api.count(path) == 1 && lookupsBefore.has_value();
        }));
        EXPECT_EQ(lookupsBefore, 0) << id.toStdString();
    }
}

TEST(CyexTvRequests, BusyChatsDontSendTooManyFrames)
{
    FakeApi api;
    // Enough for everyone who is followed, but not for the old and new ones
    FakeEvents events(250);
    auto endpoints = api.endpoints();
    endpoints.events = events.url();
    MockApplication app(endpoints);

    int id = 0;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 6000)
    {
        for (int i = 0; i < 20; i++)
        {
            app.cyexTv.userSeen(
                CHANNEL, {Platform::Twitch, QString::number(++id)}, u"a"_s);
        }
        waitFor(
            [] {
                return false;
            },
            20ms);
    }
    // The latest chatter is followed in the end
    EXPECT_TRUE(waitFor([&] {
        return events.topics.contains(u"user:twitch:" + QString::number(id));
    }));

    EXPECT_GT(events.frames.size(), 10);
    EXPECT_LE(events.mostTopics, 250);
    size_t first = 0;
    for (size_t last = 0; last < events.frames.size(); last++)
    {
        EXPECT_LE(events.frames[last].topics.size(), 100);
        while (events.frames[last].time - events.frames[first].time >= 1s)
        {
            first++;
        }
        EXPECT_LE(last - first + 1, 10);
    }
}

TEST(CyexTvRequests, UnknownChannelsUseTheDefaults)
{
    FakeApi api;
    MockApplication app(api.endpoints());
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);
    app.cyexTv.joinChannel(CHANNEL, channel);
    EXPECT_FALSE(app.cyexTv.allowsPersonalEmotes(CHANNEL));
    EXPECT_TRUE(waitFor([&] {
        return app.cyexTv.allowsPersonalEmotes(CHANNEL);
    }));
}

TEST(CyexTvRequests, LooksUpChatters)
{
    FakeApi api;
    api.answers[u"/cosmetics/users?platform=twitch&ids=129546453"_s] =
        json(R"({"users": [{"platform_user_id": "129546453",
                            "badge_id": null, "paint_id": "p"}]})");
    api.answers[u"/personal-sets/lookup"_s] = {
        {u"sets"_s, QJsonArray{QJsonObject{
                        {u"platform_user_id"_s, USER.id},
                        {u"set"_s, jsonSet(u"own"_s, {jsonEmote(u"Mine"_s)})},
                    }}},
    };
    MockApplication app(api.endpoints());
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);
    app.cyexTv.joinChannel(CHANNEL, channel);
    app.cyexTv.setChannel(CHANNEL, {}, {}, false);
    Catalog catalog;
    catalog.paints.emplace(
        u"p"_s, std::make_shared<CyexTvPaint>(u"Red"_s, u"p"_s, QColor(Qt::red),
                                              std::vector<PaintDropShadow>{}));
    app.cyexTv.setCatalog(catalog);

    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    EXPECT_TRUE(waitFor([&] {
        return app.cyexTv.paint(Platform::Twitch, u"nerixyz"_s) != nullptr &&
               app.cyexTv.personalEmote(CHANNEL, USER, {u"Mine"_s}) != nullptr;
    }));
    EXPECT_EQ(api.count(u"/personal-sets/lookup"_s), 1);
}

TEST(CyexTvRequests, LoadsAnAvatar)
{
    const auto path = u"/avatars/users?platform=twitch&ids=129546453"_s;
    FakeApi api;
    MockApplication app(api.endpoints());
    std::optional<QString> url;
    const auto load = [&] {
        url.reset();
        app.cyexTv.loadAvatar(USER, [&](const QString &result) {
            url = result;
        });
        return waitFor([&] {
            return url.has_value();
        });
    };

    EXPECT_TRUE(load());
    EXPECT_EQ(url, QString{});
    api.answers[path] = json(R"({"users": [{"platform_user_id": "129546453",
        "custom": {"sizes": [{"static_url":
            "https://cdn.cyex.tv/avatars/a/8x.webp"}]}}]})");
    EXPECT_TRUE(load());
    EXPECT_EQ(url, u"https://cdn.cyex.tv/avatars/a/8x.webp"_s);

    getSettings()->displayCyexTvAvatars = false;
    EXPECT_TRUE(load());
    EXPECT_EQ(url, QString{});
    EXPECT_EQ(api.count(path), 2);
}

TEST(CyexTvRequests, InvalidResponseKeepsWhatIsLoaded)
{
    // Answered with an empty object, like something that isn't JSON
    FakeApi api;
    api.answers[u"/sets/global"_s] = QJsonObject{};
    MockApplication app(api.endpoints());
    auto emotes = std::make_shared<EmoteMap>();
    emotes->emplace(EmoteName{u"Old"_s}, std::make_shared<const Emote>());
    app.cyexTv.setGlobalEmotes({.id = u"g"_s, .emotes = emotes});

    app.cyexTv.reloadGlobalEmotes();
    EXPECT_TRUE(waitFor([&] {
        return api.count(u"/sets/global"_s) == 1;
    }));
    waitFor(
        [] {
            return false;
        },
        200ms);
    EXPECT_NE(app.cyexTv.globalEmote({u"Old"_s}), nullptr);
}

TEST(CyexTvRequests, CachedEmotesShowRightAway)
{
    FakeApi api;
    api.answers[u"/channels/twitch/11148817"_s] =
        json(R"({"active_set_id": "1", "modifiers": "still"})");
    api.answers[u"/sets/1"_s] = jsonSet(u"1"_s, {jsonEmote(u"One"_s)});
    auto endpoints = api.endpoints();
    endpoints.cache = QUuid::createUuid().toString(QUuid::WithoutBraces);
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);
    QString file;
    {
        MockApplication app(endpoints);
        app.cyexTv.joinChannel(CHANNEL, channel);
        EXPECT_EQ(app.cyexTv.channelEmote(CHANNEL, {u"One"_s}), nullptr);
        EXPECT_TRUE(waitFor([&] {
            return app.cyexTv.channelEmote(CHANNEL, {u"One"_s}) != nullptr;
        }));
        QThreadPool::globalInstance()->waitForDone();
        file = app.getPaths().cacheFilePath(u"twitch-11148817."_s +
                                            endpoints.cache);
        EXPECT_TRUE(QFile::exists(file));
    }
    {
        MockApplication app(endpoints);
        app.cyexTv.joinChannel(CHANNEL, channel);
        EXPECT_NE(app.cyexTv.channelEmote(CHANNEL, {u"One"_s}), nullptr);
        const auto name = app.cyexTv.parseModifiedName(CHANNEL, u"One+s+w"_s);
        ASSERT_TRUE(name.has_value());
        EXPECT_EQ(name->modifiers, Modifiers{Modifier::Wide});
    }
    QThreadPool::globalInstance()->waitForDone();
    QFile::remove(file);
}

TEST(CyexTvVanity, KeepsThePositionOnThisDevice)
{
    using namespace vanity::detail;

    auto remote = normalizeLayout({.order = {u"7"_s, u"m"_s, u"c"_s}});
    EXPECT_EQ(syncedLayout(remote, true), remote);
    auto local = syncedLayout(remote, false);
    EXPECT_EQ(std::ranges::count(local.order, u"cx"_s), 0);
    local.order.insert(local.order.begin(), u"cx"_s);
    local.hidden.insert(u"cx"_s);

    const auto changed = normalizeLayout({
        .order = {u"c"_s, u"7"_s, u"m"_s},
        .hidden = {u"m"_s},
    });
    const auto merged = keepUnsyncedSlot(changed, local);
    EXPECT_EQ(merged.order.front(), u"cx"_s);
    EXPECT_EQ(std::ranges::count(merged.order, u"cx"_s), 1);
    EXPECT_TRUE(merged.hidden.contains(u"cx"_s));
    EXPECT_EQ(syncedLayout(merged, false), syncedLayout(changed, false));
    // With the slot in its usual place, nothing is left to save here
    EXPECT_EQ(keepUnsyncedSlot(changed, changed), changed);
}

TEST(CyexTvRequests, NothingIsRequestedWhileOff)
{
    FakeApi api;
    MockApplication app(api.endpoints());
    auto &settings = app.settings;
    for (auto *setting :
         {&settings.enableCyexTvGlobalEmotes,
          &settings.enableCyexTvChannelEmotes,
          &settings.enableCyexTvPersonalEmotes, &settings.enableCyexTvModifiers,
          &settings.enableCyexTvLiveUpdates, &settings.showBadgesCyexTv,
          &settings.displayCyexTvPaints, &settings.displayCyexTvNameFonts})
    {
        *setting = false;
    }
    auto channel = std::make_shared<Channel>(u"a"_s, Channel::Type::None);
    app.cyexTv.initialize();
    app.cyexTv.joinChannel(CHANNEL, channel);
    app.cyexTv.userSeen(CHANNEL, USER, u"nerixyz"_s);
    EXPECT_FALSE(waitFor(
        [&] {
            return !api.requests.empty();
        },
        1s));

    // Turning something on loads it without a restart
    settings.enableCyexTvGlobalEmotes = true;
    EXPECT_TRUE(waitFor([&] {
        return api.count(u"/sets/global"_s) == 1;
    }));
    settings.showBadgesCyexTv = true;
    EXPECT_TRUE(waitFor([&] {
        return api.count(u"/cosmetics"_s) == 1;
    }));
    settings.enableCyexTvChannelEmotes = true;
    EXPECT_TRUE(waitFor([&] {
        return api.count(u"/channels/twitch/11148817"_s) == 1;
    }));
}
