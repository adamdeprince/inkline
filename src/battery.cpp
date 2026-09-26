#include "rmt/battery.hpp"
#include <QJsonArray>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <algorithm>

namespace rmt {
namespace {
QString read_value(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(file.readAll()).trimmed();
}
BatteryInfo supply(const QString &path) {
    bool valid = false;
    const int value = read_value(path + "/capacity").toInt(&valid);
    if (!valid) return {};
    return {std::clamp(value, 0, 100), read_value(path + "/status")};
}
}

QString BatteryInfo::percentage() const {
    return available() ? QString::number(percent) + '%' : "--";
}
QString BatteryInfo::compact() const {
    QString value = "Battery " + percentage();
    if (status.compare("Charging", Qt::CaseInsensitive) == 0) value += " · charging";
    else if (status.compare("Full", Qt::CaseInsensitive) == 0) value += " · full";
    return value;
}
QString BatteryInfo::report() const {
    if (!available()) return "Battery information is unavailable.";
    QString value = "Battery: " + percentage();
    if (!status.isEmpty() && status.compare("Unknown", Qt::CaseInsensitive) != 0)
        value += "\nStatus: " + status;
    return value;
}

BatteryInfo read_battery(const QString &requested_root) {
    const QString root = requested_root.isEmpty()
        ? qEnvironmentVariable("INKLINE_BATTERY_ROOT", "/sys/class/power_supply")
        : requested_root;
    QDir directory(root);
    BatteryInfo fallback;
    for (const auto &name : directory.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QString path = directory.filePath(name);
        if (read_value(path + "/present") == "0") continue;
        const auto info = supply(path);
        if (!info.available()) continue;
        if (read_value(path + "/type").compare("Battery", Qt::CaseInsensitive) == 0) return info;
        if (!fallback.available()) fallback = info;
    }
    return fallback;
}

QString ModemInfo::compact() const {
    if (!selected || policy == "off") return "Modem off";
    if (state == "dialing" || state == "negotiating") return "Modem dialing";
    if (state == "disconnecting") return "Modem hanging up";
    if (state == "ready") return "Modem PPP ready";
    if (state == "online") return "Modem connected";
    if (state == "failed") return "Modem failed";
    return policy == "auto" ? "Modem auto · idle" : "Modem disconnected";
}
ModemInfo read_modem(const QString &status_path, const QString &settings_path) {
    auto object = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
    };
    const auto settings = object(settings_path.isEmpty() ? qEnvironmentVariable("INKLINE_MODEM_SETTINGS", QDir::home().filePath(".config/inkline-outpost/modem.json")) : settings_path);
    const auto state = object(status_path.isEmpty() ? qEnvironmentVariable("INKLINE_MODEM_STATUS", "/run/rm-usb/modem-status.json") : status_path);
    ModemInfo result;
    result.number = settings.value("number").toString(state.value("number").toString("#777"));
    result.idle_seconds = settings.value("idle_seconds").toInt(state.value("idle_seconds").toInt(0));
    result.selected = state.value("selected").toBool();
    result.policy = state.value("policy").toString("off");
    result.state = state.value("state").toString("off");
    result.call_number = state.value("call_number").toString(result.number);
    result.connections = state.value("connections").toInt();
    result.connected_seconds = state.value("connected_seconds").toInt();
    result.idle_remaining = state.value("idle_remaining").toInt(-1);
    result.message = state.value("message").toString();
    const auto proxy = object(qEnvironmentVariable("INKLINE_PROXY_STATUS", "/run/rm-usb/proxy-status.json"));
    result.sharing = state.value("sharing").toBool();
    result.sharing_active = proxy.value("sharing_active").toBool();
    result.wifi_ip = proxy.value("wifi_ip").toString();
    result.proxy_port = proxy.value("proxy_port").toInt(1080);
    result.sharing_message = proxy.value("sharing_message").toString();
    return result;
}
RadioInfo read_radio() {
    auto object = [](const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(f.readAll()).object() : QJsonObject{}; };
    const auto state = object(qEnvironmentVariable("INKLINE_GOTENNA_STATUS", "/run/rm-usb/gotenna-status.json"));
    const auto settings = object(qEnvironmentVariable("INKLINE_GOTENNA_SETTINGS", QDir::home().filePath(".config/inkline-outpost/gotenna.json")));
    RadioInfo result;
    result.state = state.value("state").toString("off");
    result.name = settings.value("nodeName").toString();
    const auto gid = quint64(settings.value("gid").toDouble());
    result.gid = gid ? QString::number(gid) : "assigned on first connection";
    result.ipv4 = state.value("ipv4").toString(); result.ipv6 = state.value("ipv6").toString();
    const auto gateway = quint64(state.value("gateway").toDouble());
    result.gateway = gateway ? QString::number(gateway) : "No Internet gateway discovered";
    QStringList peers;
    for (const auto &value : state.value("peers").toArray()) {
        const auto peer = value.toObject();
        QString name = peer.value("dnsName").toString();
        if (name.isEmpty()) name = QString("radio-%1.mesh").arg(quint64(peer.value("gid").toDouble()), 12, 16, QChar('0'));
        peers.append(name + "  " + peer.value("ipv6").toString());
    }
    result.peers = peers.join('\n'); result.message = state.value("lastError").toString();
    return result;
}
}
