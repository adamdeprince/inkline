#include "rmt/wifi_settings.hpp"
#include "rmt/settings_navigation.hpp"

#include <QCoreApplication>
#include <QFontMetricsF>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>
#include <algorithm>
#include <cmath>

namespace rmt {
namespace {
void font(QPainter &p, int size, bool bold = false) {
    QFont value("Noto Sans"); value.setPixelSize(size); value.setBold(bold); p.setFont(value);
}
void button(QPainter &p, const QRectF &box, const QString &text, bool active, bool focused) {
    p.fillRect(box, active ? Qt::black : Qt::white); p.setPen(QPen(Qt::black, 1)); p.drawRect(box);
    p.setPen(active ? Qt::white : Qt::black); p.drawText(box.adjusted(8, 0, -8, 0), Qt::AlignCenter, text);
    if (focused) { p.setPen(QPen(active ? Qt::white : Qt::black, 2, Qt::DashLine)); p.drawRect(box.adjusted(4, 4, -4, -4)); }
}
}

WifiSettings::WifiSettings(std::function<void()> changed, const QString &directory)
    : changed_(std::move(changed)) {
    program_ = directory.isEmpty() ? QCoreApplication::applicationDirPath() + "/inkline-wifi" : directory + "/inkline-wifi";
    QObject::connect(&process_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                     this, [this](int code, QProcess::ExitStatus status) { finished(code, status); });
    QObject::connect(&process_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) { action_ = Action::None; message_ = "Could not start inkline-wifi."; changed_(); }
    });
}

WifiSettings::~WifiSettings() { close(); }

void WifiSettings::open() {
    open_ = true; focus_ = selected_ = first_ = 0; password_page_ = confirm_new_ = confirm_forget_ = false; password_.clear(); refresh();
}

void WifiSettings::close() {
    open_ = false;
    password_.fill(QChar(0)); password_.clear(); password_page_ = false;
    if (process_.state() != QProcess::NotRunning) { process_.kill(); process_.waitForFinished(500); }
    action_ = Action::None;
}

int WifiSettings::visible_rows() const { return std::max(1, int((panel_.height() - 294) / 62)); }

QRectF WifiSettings::network_box(int visible_index) const {
    return {panel_.left() + 22, panel_.top() + 112 + visible_index * 62, panel_.width() - 44, 54};
}

QRectF WifiSettings::control(int index) const {
    const qreal x = panel_.left() + 22, width = panel_.width() - 44;
    if (index >= 3) return SettingsNavigation::button(panel_, index - 3);
    if (password_page_) {
        const qreal w = (width - 12) / 2;
        return {x + (index - 1) * (w + 12), panel_.bottom() - 132, w, 50};
    }
    if (index <= 2) { const qreal w = (width - 20) / 3; return {x + index * (w + 10), panel_.bottom() - 132, w, 50}; }
    return {};
}

QRectF WifiSettings::password_box() const {
    return {panel_.left() + 22, panel_.top() + 194, panel_.width() - 44, 62};
}

void WifiSettings::refresh() {
    if (!open_) return;
    confirm_new_ = confirm_forget_ = false;
    message_ = "Scanning… Scans stay in RAM.";
    start(Action::List, {"list", "--json"});
}

void WifiSettings::start(Action action, const QStringList &arguments, const QByteArray &input) {
    if (busy()) return;
    action_ = action; action_ssid_ = action == Action::List ? QString() : (arguments.isEmpty() ? QString() : arguments.last());
    process_.setProgram(program_); process_.setArguments(arguments); process_.start(QIODevice::ReadWrite);
    if (!process_.waitForStarted(500)) { action_ = Action::None; message_ = "Could not start inkline-wifi."; changed_(); return; }
    if (!input.isNull()) { process_.write(input); process_.write("\n"); process_.closeWriteChannel(); }
    changed_();
}

void WifiSettings::parse_list(const QByteArray &output) {
    QJsonParseError error{}; const auto document = QJsonDocument::fromJson(output, &error);
    if (error.error != QJsonParseError::NoError || !document.isArray()) { message_ = "inkline-wifi returned an invalid network list."; return; }
    networks_.clear();
    for (const auto value : document.array()) {
        const auto object = value.toObject(); wifi::Network item;
        item.ssid = object["ssid"].toString(); item.bssid = object["bssid"].toString();
        item.signal = object["signal"].toInt(-100); item.frequency = object["frequency"].toInt();
        item.saved_id = object["saved_id"].toInt(-1); item.current = object["current"].toBool();
        const auto security = object["security"].toString();
        item.security = security == "open" ? wifi::Security::Open : security == "WPA personal" ? wifi::Security::Personal : wifi::Security::Unsupported;
        if (!item.ssid.isEmpty()) networks_.push_back(item);
    }
    clamp_focus(); message_ = networks_.empty() ? "No networks found. Choose Refresh to scan again."
                                                : QString("%1 network%2. ● connected · ◆ saved.").arg(networks_.size()).arg(networks_.size() == 1 ? "" : "s");
}

void WifiSettings::finished(int exit_code, QProcess::ExitStatus status) {
    const auto action = action_; const auto ssid = action_ssid_; action_ = Action::None;
    const QByteArray output = process_.readAllStandardOutput();
    const QString error = QString::fromUtf8(process_.readAllStandardError()).trimmed();
    if (status != QProcess::NormalExit || exit_code != 0) {
        message_ = error.isEmpty() ? "Wi-Fi action failed." : error;
    } else if (action == Action::List) parse_list(output);
    else {
        message_ = action == Action::Connect ? "Connected to " + ssid + "." : "Forgot " + ssid + ".";
        if (open_) QTimer::singleShot(0, this, [this] { refresh(); });
    }
    changed_();
}

void WifiSettings::clamp_focus() {
    focus_ = std::clamp(focus_, 0, std::max(0, total_focus() - 1));
    const int count = int(networks_.size()), rows = visible_rows();
    selected_ = std::clamp(selected_, 0, std::max(0, count - 1));
    if (focus_ < count) {
        if (focus_ < first_) first_ = focus_;
        if (focus_ >= first_ + rows) first_ = focus_ - rows + 1;
    }
    first_ = std::clamp(first_, 0, std::max(0, count - rows));
}

void WifiSettings::connect_selected() {
    if (busy() || networks_.empty()) { message_ = "Choose a network first."; return; }
    const auto &item = networks_[size_t(selected_)]; confirm_forget_ = false;
    if (item.current) { message_ = "Already connected to " + item.ssid + "."; return; }
    if (item.saved_id >= 0) {
        message_ = "Connecting to saved network " + item.ssid + "… No storage write.";
        start(Action::Connect, {"connect", "--json", item.ssid}); return;
    }
    if (item.security == wifi::Security::Unsupported) { message_ = "This network uses enterprise, WEP, or SAE-only security, which is not supported yet."; return; }
    if (item.security == wifi::Security::Personal) {
        action_ssid_ = item.ssid; password_page_ = true; password_.clear(); message_ = "Enter the WPA password. It stays in RAM and is sent through a private pipe."; focus_ = 0; return;
    }
    if (!confirm_new_) { confirm_new_ = true; message_ = "Open network. Press Connect again to join and save it with one storage write."; return; }
    message_ = "Connecting to " + item.ssid + "…"; start(Action::Connect, {"connect", "--json", "--open", item.ssid});
}

void WifiSettings::forget_selected() {
    if (busy() || networks_.empty()) { message_ = "Choose a saved network first."; return; }
    const auto &item = networks_[size_t(selected_)]; confirm_new_ = false;
    if (item.saved_id < 0) { message_ = "That network is not saved."; return; }
    if (!confirm_forget_) { confirm_forget_ = true; message_ = "Press Confirm forget to remove it and write the Wi-Fi file once."; return; }
    message_ = "Forgetting " + item.ssid + "…"; start(Action::Forget, {"forget", "--json", "--yes", item.ssid});
}

WifiSettings::Result WifiSettings::activate() {
    const int navigation = focus_ - (password_page_ ? 0 : int(networks_.size())) - 3;
    if (navigation >= 0 && navigation < SettingsNavigation::Count) {
        if (navigation == SettingsNavigation::Wifi) return Stay;
        close();
        const Result results[] = {Main, Shortcuts, Back, Stay, Done};
        return results[navigation];
    }
    if (password_page_) {
        if (focus_ == 0) focus_ = 1;
        else if (focus_ == 1) {
            const int bytes = password_.toUtf8().size();
            if (bytes < 8 || bytes > 63) { message_ = "A WPA password must contain 8 to 63 UTF-8 bytes."; return Stay; }
            const QString target = action_ssid_;
            QByteArray secret = password_.toUtf8(); password_.fill(QChar(0)); password_.clear(); password_page_ = false;
            message_ = "Connecting to " + target + "… The profile is saved only after association succeeds.";
            start(Action::Connect, {"connect", "--json", "--password-stdin", target}, secret); secret.fill('\0');
        } else { password_.fill(QChar(0)); password_.clear(); password_page_ = false; focus_ = selected_; message_ = "Connection cancelled; nothing was saved."; }
        changed_(); return Stay;
    }
    const int count = int(networks_.size());
    if (focus_ < count) { selected_ = focus_; confirm_new_ = confirm_forget_ = false; message_ = "Selected " + networks_[size_t(focus_)].ssid + ". Choose Connect or Forget."; }
    else switch (focus_ - count) {
        case 0: refresh(); break;
        case 1: connect_selected(); break;
        case 2: forget_selected(); break;
    }
    changed_(); return Stay;
}

WifiSettings::Result WifiSettings::key(const MappedInput &event) {
    if (event.type != QEvent::KeyPress) return Stay;
    if (password_page_) {
        if (event.key == Qt::Key_Escape) { focus_ = 2; return activate(); }
        if (event.key == Qt::Key_Tab || event.key == Qt::Key_Down) focus_ = (focus_ + 1) % 8;
        else if (event.key == Qt::Key_Backtab || event.key == Qt::Key_Up) focus_ = (focus_ + 7) % 8;
        else if ((event.key == Qt::Key_Return || event.key == Qt::Key_Enter) && !event.repeat) return activate();
        else if (focus_ == 0 && event.key == Qt::Key_Backspace && !password_.isEmpty()) password_.chop(1);
        else if (focus_ == 0 && !(event.modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) && !event.text.contains('\n') && !event.text.contains('\r')) password_ += event.text;
        changed_(); return Stay;
    }
    if (event.key == Qt::Key_Escape) { close(); return Done; }
    if (event.key == Qt::Key_PageUp) { close(); return Back; }
    const int total = std::max(1, total_focus());
    if (event.key == Qt::Key_Tab || event.key == Qt::Key_Down) focus_ = (focus_ + 1) % total;
    else if (event.key == Qt::Key_Backtab || event.key == Qt::Key_Up) focus_ = (focus_ + total - 1) % total;
    else if ((event.key == Qt::Key_Return || event.key == Qt::Key_Enter || event.key == Qt::Key_Space) && !event.repeat) return activate();
    confirm_new_ = confirm_forget_ = false; clamp_focus(); changed_(); return Stay;
}

WifiSettings::Result WifiSettings::click(const QPointF &point) {
    const int navigation = SettingsNavigation::hit(panel_, point);
    if (navigation >= 0) { focus_ = (password_page_ ? 0 : int(networks_.size())) + 3 + navigation; return activate(); }
    if (password_page_) {
        if (password_box().contains(point)) { focus_ = 0; changed_(); return Stay; }
        for (int i = 1; i <= 2; ++i) if (control(i).contains(point)) { focus_ = i; return activate(); }
        return Stay;
    }
    for (int row = 0; row < visible_rows(); ++row) {
        const int index = first_ + row;
        if (index < int(networks_.size()) && network_box(row).contains(point)) { focus_ = selected_ = index; confirm_new_ = confirm_forget_ = false; changed_(); return Stay; }
    }
    for (int i = 0; i < control_count(); ++i) if (control(i).contains(point)) { focus_ = int(networks_.size()) + i; return activate(); }
    return Stay;
}

void WifiSettings::scroll(qreal pixels) {
    if (password_page_ || networks_.empty()) return;
    const int rows = std::max(1, int(std::lround(std::abs(pixels) / 54)));
    first_ += pixels > 0 ? rows : -rows;
    first_ = std::clamp(first_, 0, std::max(0, int(networks_.size()) - visible_rows()));
    focus_ = std::clamp(focus_, first_, std::min(int(networks_.size()) - 1, first_ + visible_rows() - 1)); selected_ = focus_; changed_();
}

void WifiSettings::paint(QPainter &p, const QRectF &panel) {
    panel_ = panel; clamp_focus(); p.fillRect(panel, Qt::white); p.setPen(QPen(Qt::black, 2)); p.drawRect(panel);
    if (password_page_) {
        const QString ssid = action_ssid_;
        font(p, 30, true); p.drawText(QRectF(panel.left() + 22, panel.top() + 18, panel.width() - 44, 46), Qt::AlignVCenter, "Join " + ssid);
        font(p, 19); p.drawText(QRectF(panel.left() + 22, panel.top() + 76, panel.width() - 44, 88), Qt::TextWordWrap,
            "The password stays in RAM. Inkline saves the network only after it connects successfully, using one configuration write.");
        p.setPen(QPen(Qt::black, focus_ == 0 ? 3 : 1)); p.drawRect(password_box());
        font(p, 27); p.drawText(password_box().adjusted(12, 0, -12, 0), Qt::AlignVCenter, QString(password_.size(), QChar(0x2022)));
        font(p, 18); p.drawText(QRectF(panel.left() + 22, panel.top() + 278, panel.width() - 44, 90), Qt::TextWordWrap, message_);
        font(p, 21); button(p, control(1), "Connect and save", false, focus_ == 1); button(p, control(2), "Cancel", false, focus_ == 2);
        SettingsNavigation::paint(p, panel, SettingsNavigation::Wifi, focus_ - 3); return;
    }
    font(p, 30, true); p.drawText(QRectF(panel.left() + 22, panel.top() + 18, panel.width() - 44, 46), Qt::AlignVCenter, "Wi-Fi");
    font(p, 17); p.drawText(QRectF(panel.left() + 22, panel.top() + 64, panel.width() - 44, 42), Qt::TextWordWrap,
        "Scanning and switching a saved network stay in RAM. Saving a new network or forgetting one writes the firmware Wi-Fi file once.");
    const int rows = visible_rows();
    for (int row = 0; row < rows; ++row) {
        const int index = first_ + row; if (index >= int(networks_.size())) break;
        const auto &item = networks_[size_t(index)]; const auto box = network_box(row);
        p.fillRect(box, item.current ? Qt::black : Qt::white); p.setPen(QPen(Qt::black, 1)); p.drawRect(box);
        p.setPen(item.current ? Qt::white : Qt::black); font(p, 21, true);
        const QString marks = QString(item.current ? "● " : "") + QString(item.saved_id >= 0 ? "◆ " : "");
        p.drawText(box.adjusted(10, 0, -260, 0), Qt::AlignVCenter, QFontMetricsF(p.font()).elidedText(marks + item.ssid, Qt::ElideRight, int(box.width() - 280)));
        font(p, 17); const QString signal = item.signal <= -100 ? "not visible" : QString("%1 dBm").arg(item.signal);
        p.drawText(box.adjusted(box.width() - 250, 0, -10, 0), Qt::AlignRight | Qt::AlignVCenter,
                   wifi::Client::security_name(item.security) + " · " + signal);
        if (selected_ == index && !item.current) { p.setPen(QPen(Qt::black, 2)); p.drawRect(box.adjusted(2, 2, -2, -2)); }
        if (focus_ == index) { p.setPen(QPen(item.current ? Qt::white : Qt::black, 2, Qt::DashLine)); p.drawRect(box.adjusted(5, 5, -5, -5)); }
    }
    font(p, 17); p.setPen(Qt::black);
    p.drawText(QRectF(panel.left() + 22, panel.bottom() - 186, panel.width() - 44, 48), Qt::TextWordWrap,
               busy() ? "Working… " + message_ : message_);
    const int count = int(networks_.size()); font(p, 20);
    button(p, control(0), "Refresh", false, focus_ == count);
    button(p, control(1), confirm_new_ ? "Confirm connect" : "Connect", false, focus_ == count + 1);
    button(p, control(2), confirm_forget_ ? "Confirm forget" : "Forget", false, focus_ == count + 2);
    SettingsNavigation::paint(p, panel, SettingsNavigation::Wifi, focus_ - count - 3);
}
}
