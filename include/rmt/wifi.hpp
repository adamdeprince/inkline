#ifndef RMT_WIFI_HPP
#define RMT_WIFI_HPP

#include <QByteArray>
#include <QString>
#include <vector>

namespace rmt::wifi {

enum class Security { Open, Personal, Unsupported };

struct Network {
    QString ssid;
    QString bssid;
    QString flags;
    int frequency = 0;
    int signal = -100;
    int saved_id = -1;
    bool current = false;
    Security security = Security::Unsupported;
};

struct Status {
    QString state;
    QString ssid;
    QString address;
    int saved_id = -1;
};

// Thin client for wpa_supplicant's private Unix control socket. Secrets travel
// in a root-only datagram and never appear in argv, logs, or shell history.
class Client {
public:
    explicit Client(QString socket_path = {});
    QByteArray command(const QByteArray &request, int timeout_ms = 3000) const;
    Status status() const;
    std::vector<Network> networks(bool scan = true) const;
    void connect_saved(int id, const QString &ssid, int timeout_ms = 15000) const;
    void connect_new(const QString &ssid, Security security, const QString &password,
                     int timeout_ms = 15000) const;
    void disconnect() const;
    void forget(const QString &ssid) const;

    static Status parse_status(const QByteArray &text);
    static std::vector<Network> parse_networks(const QByteArray &scan,
                                                const QByteArray &saved,
                                                const Status &status);
    static QString security_name(Security value);
    static QByteArray encode_ssid(const QString &text);
    static QByteArray encode_password(const QString &text);
private:
    QString socket_path_;
    static void require_ok(const QByteArray &reply, const char *operation);
    void wait_connected(const QString &ssid, int timeout_ms) const;
};

}
#endif
