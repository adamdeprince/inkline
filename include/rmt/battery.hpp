#ifndef RMT_BATTERY_HPP
#define RMT_BATTERY_HPP
#include <QString>

namespace rmt {
struct BatteryInfo {
    int percent = -1;
    QString status;
    bool available() const { return percent >= 0; }
    QString percentage() const;
    QString compact() const;
    QString report() const;
};

// Linux power-supply sysfs is read-only and memory backed. Tests can supply a
// fixture root; production uses /sys/class/power_supply.
BatteryInfo read_battery(const QString &root = {});

struct ModemInfo {
    bool selected = false;
    bool sharing = false, sharing_active = false;
    QString wifi_ip, sharing_message;
    int proxy_port = 1080;
    QString policy = "off", state = "off", number = "#777", call_number = "#777", message;
    int idle_seconds = 0, connections = 0, connected_seconds = 0, idle_remaining = -1;
    QString compact() const;
};
// Read-only status from the proxy controller; never probes or dials a modem.
ModemInfo read_modem(const QString &status_path = {}, const QString &settings_path = {});
struct RadioInfo {
    QString state = "off", name, gid, ipv4, ipv6, peers, gateway, message;
};
RadioInfo read_radio();
}
#endif
