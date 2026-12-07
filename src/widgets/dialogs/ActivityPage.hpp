#pragma once

#include "providers/twitch/ActivityChannel.hpp"

#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QSpinBox;
class QToolButton;

namespace chatterino {

class ActivityPage : public QWidget
{
public:
    explicit ActivityPage(QWidget *parent);
    void setConfig(const activityfeed::Config &config);
    activityfeed::Config config() const;
    void selectChannel(const ChannelPtr &channel);
    bool validate();

private:
    void addSource(const MultiChannel::Spec &source, bool selected);
    bool addInput();
    void updateAlerts();
    QCheckBox *allOpen_;
    QListWidget *sources_;
    QComboBox *platform_;
    QLineEdit *name_;
    QLabel *error_;
    QWidget *sourceControls_;
    QPlainTextEdit *hiddenUsers_;
    QToolButton *unhideAccount_;
    activityfeed::OpenChatFilter openChatFilter_;
    QHash<activityfeed::EventType, QCheckBox *> alerts_;
    std::array<QSpinBox *, 4> minimum_{};
};

}  // namespace chatterino
