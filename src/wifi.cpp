#include "rmt/wifi.hpp"

#include <QElapsedTimer>
#include <QFile>
#include <QThread>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <stdexcept>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace rmt::wifi {
namespace {
std::runtime_error failure(const QString &message) { return std::runtime_error(message.toStdString()); }

QByteArray field(const QByteArray &line, int index) {
    const auto parts = line.split('\t');
    return index >= 0 && index < parts.size() ? parts[index] : QByteArray{};
}

Security classify(const QString &flags) {
    if (flags.contains("EAP", Qt::CaseInsensitive) || flags.contains("WEP", Qt::CaseInsensitive))
        return Security::Unsupported;
    if (flags.contains("PSK", Qt::CaseInsensitive)) return Security::Personal;
    if (flags.contains("SAE", Qt::CaseInsensitive)) return Security::Unsupported;
    if (!flags.contains("WPA", Qt::CaseInsensitive) && !flags.contains("RSN", Qt::CaseInsensitive))
        return Security::Open;
    return Security::Unsupported;
}

QByteArray quote_secret(const QString &text) {
    const QByteArray bytes = text.toUtf8();
    if (bytes.contains('\0') || bytes.contains('\n') || bytes.contains('\r'))
        throw failure("Wi-Fi passwords cannot contain NUL or newline characters.");
    QByteArray value("\"");
    for (const char c : bytes) {
        if (c == '\\' || c == '"') value += '\\';
        value += c;
    }
    value += '"';
    return value;
}

int environment_milliseconds(const char *name, int fallback) {
    bool ok = false;
    const int value = qEnvironmentVariableIntValue(name, &ok);
    return ok && value >= 0 ? value : fallback;
}
}

Client::Client(QString socket_path) : socket_path_(std::move(socket_path)) {
    if (socket_path_.isEmpty()) socket_path_ = qEnvironmentVariable("INKLINE_WPA_SOCKET", "/run/wpa_supplicant/wlan0");
}

QByteArray Client::command(const QByteArray &request, int timeout_ms) const {
    if (request.isEmpty() || request.contains('\0') || request.contains('\n') || request.contains('\r'))
        throw failure("Invalid wpa_supplicant control command.");
    const QByteArray server = QFile::encodeName(socket_path_);
    if (server.size() >= int(sizeof(sockaddr_un::sun_path))) throw failure("Wi-Fi control socket path is too long.");
    const int descriptor = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (descriptor < 0) throw failure(QString("Could not open Wi-Fi control socket: %1").arg(QString::fromLocal8Bit(std::strerror(errno))));
    static std::atomic<unsigned> serial{0};
    const QByteArray local = QByteArray("/tmp/inkline-wpa-") + QByteArray::number(::getpid()) + '-' + QByteArray::number(serial++);
    ::unlink(local.constData());
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, local.constData(), size_t(local.size() + 1));
#ifdef __APPLE__
    address.sun_len = uint8_t(offsetof(sockaddr_un, sun_path) + local.size() + 1);
#endif
    auto cleanup = [&] { ::close(descriptor); ::unlink(local.constData()); };
    const socklen_t local_length = socklen_t(offsetof(sockaddr_un, sun_path) + local.size() + 1);
    if (::bind(descriptor, reinterpret_cast<sockaddr *>(&address), local_length) < 0) {
        const auto message = QString::fromLocal8Bit(std::strerror(errno)); cleanup();
        throw failure("Could not bind temporary Wi-Fi control socket: " + message);
    }
    if (::chmod(local.constData(), 0600) < 0) {
        const auto message = QString::fromLocal8Bit(std::strerror(errno)); cleanup();
        throw failure("Could not protect temporary Wi-Fi control socket: " + message);
    }
    sockaddr_un peer{}; peer.sun_family = AF_UNIX;
    std::memcpy(peer.sun_path, server.constData(), size_t(server.size() + 1));
#ifdef __APPLE__
    peer.sun_len = uint8_t(offsetof(sockaddr_un, sun_path) + server.size() + 1);
#endif
    const socklen_t peer_length = socklen_t(offsetof(sockaddr_un, sun_path) + server.size() + 1);
    if (::connect(descriptor, reinterpret_cast<sockaddr *>(&peer), peer_length) < 0) {
        const auto message = QString::fromLocal8Bit(std::strerror(errno)); cleanup();
        throw failure("Could not connect to wpa_supplicant: " + message);
    }
    if (::send(descriptor, request.constData(), size_t(request.size()), 0) != request.size()) {
        const auto message = QString::fromLocal8Bit(std::strerror(errno)); cleanup();
        throw failure("Could not send Wi-Fi command: " + message);
    }
    pollfd ready{descriptor, POLLIN, 0};
    if (::poll(&ready, 1, timeout_ms) <= 0) { cleanup(); throw failure("Timed out waiting for wpa_supplicant."); }
    QByteArray reply(65536, Qt::Uninitialized);
    const auto length = ::recv(descriptor, reply.data(), size_t(reply.size()), 0);
    if (length < 0) {
        const auto message = QString::fromLocal8Bit(std::strerror(errno)); cleanup();
        throw failure("Could not read Wi-Fi response: " + message);
    }
    cleanup(); reply.resize(int(length));
    while (reply.endsWith('\n') || reply.endsWith('\r')) reply.chop(1);
    return reply;
}

Status Client::parse_status(const QByteArray &text) {
    Status result;
    for (const auto &line : text.split('\n')) {
        const int split = line.indexOf('='); if (split < 0) continue;
        const auto name = line.left(split), value = line.mid(split + 1);
        if (name == "wpa_state") result.state = QString::fromUtf8(value);
        else if (name == "ssid") result.ssid = QString::fromUtf8(value);
        else if (name == "ip_address") result.address = QString::fromUtf8(value);
        else if (name == "id") { bool ok = false; const int id = value.toInt(&ok); if (ok) result.saved_id = id; }
    }
    return result;
}

Status Client::status() const { return parse_status(command("STATUS")); }

QByteArray Client::encode_ssid(const QString &text) { return text.toUtf8().toHex(); }
QByteArray Client::encode_password(const QString &text) { return quote_secret(text); }

std::vector<Network> Client::parse_networks(const QByteArray &scan, const QByteArray &saved, const Status &status) {
    std::vector<Network> result;
    for (const auto &line : scan.split('\n')) {
        if (line.isEmpty() || line.startsWith("bssid")) continue;
        Network item;
        item.bssid = QString::fromUtf8(field(line, 0));
        bool frequency_ok = false, signal_ok = false;
        item.frequency = field(line, 1).toInt(&frequency_ok);
        item.signal = field(line, 2).toInt(&signal_ok);
        item.flags = QString::fromUtf8(field(line, 3));
        item.ssid = QString::fromUtf8(field(line, 4));
        if (item.ssid.isEmpty() || !frequency_ok || !signal_ok) continue;
        item.security = classify(item.flags);
        const auto duplicate = std::find_if(result.begin(), result.end(), [&](const Network &value) { return value.ssid == item.ssid; });
        if (duplicate == result.end()) result.push_back(item);
        else if (item.signal > duplicate->signal) {
            const int id = duplicate->saved_id; const bool current = duplicate->current;
            *duplicate = item; duplicate->saved_id = id; duplicate->current = current;
        }
    }
    for (const auto &line : saved.split('\n')) {
        if (line.isEmpty() || line.startsWith("network id")) continue;
        bool ok = false; const int id = field(line, 0).toInt(&ok); if (!ok) continue;
        const QString ssid = QString::fromUtf8(field(line, 1)); if (ssid.isEmpty()) continue;
        auto item = std::find_if(result.begin(), result.end(), [&](const Network &value) { return value.ssid == ssid; });
        if (item == result.end()) { Network hidden; hidden.ssid = ssid; hidden.saved_id = id; hidden.signal = -100; result.push_back(hidden); item = result.end() - 1; }
        item->saved_id = id;
        item->current = id == status.saved_id || (!status.ssid.isEmpty() && ssid == status.ssid && status.state == "COMPLETED");
    }
    std::stable_sort(result.begin(), result.end(), [](const Network &left, const Network &right) {
        if (left.current != right.current) return left.current;
        if ((left.saved_id >= 0) != (right.saved_id >= 0)) return left.saved_id >= 0;
        return left.signal > right.signal;
    });
    return result;
}

std::vector<Network> Client::networks(bool scan) const {
    if (scan) {
        const auto reply = command("SCAN");
        if (reply != "OK" && !reply.startsWith("FAIL-BUSY")) require_ok(reply, "start Wi-Fi scan");
        QThread::msleep(unsigned(environment_milliseconds("INKLINE_WIFI_SCAN_DELAY_MS", 1400)));
    }
    return parse_networks(command("SCAN_RESULTS"), command("LIST_NETWORKS"), status());
}

void Client::require_ok(const QByteArray &reply, const char *operation) {
    if (reply == "OK") return;
    throw failure(QString("Could not %1: %2").arg(operation, QString::fromUtf8(reply)));
}

void Client::wait_connected(const QString &ssid, int timeout_ms) const {
    if (timeout_ms <= 0) return;
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < timeout_ms) {
        const auto current = status();
        if (current.state == "COMPLETED" && current.ssid == ssid) return;
        QThread::msleep(400);
    }
    throw failure(QString("Timed out connecting to %1.").arg(ssid));
}

void Client::connect_saved(int id, const QString &ssid, int timeout_ms) const {
    if (id < 0) throw failure("The selected network is not saved.");
    require_ok(command("SELECT_NETWORK " + QByteArray::number(id)), "select saved Wi-Fi network");
    wait_connected(ssid, environment_milliseconds("INKLINE_WIFI_CONNECT_TIMEOUT_MS", timeout_ms));
}

void Client::connect_new(const QString &ssid, Security security, const QString &password, int timeout_ms) const {
    if (ssid.isEmpty()) throw failure("The network name cannot be empty.");
    if (security == Security::Unsupported) throw failure("Inkline does not configure enterprise, WEP, or SAE-only networks yet.");
    const QByteArray password_bytes = password.toUtf8();
    if (security == Security::Personal && (password_bytes.size() < 8 || password_bytes.size() > 63))
        throw failure("A WPA password must contain 8 to 63 UTF-8 bytes.");
    bool id_ok = false; const int id = command("ADD_NETWORK").toInt(&id_ok);
    if (!id_ok || id < 0) throw failure("wpa_supplicant did not create a network profile.");
    bool saved = false;
    try {
        require_ok(command("SET_NETWORK " + QByteArray::number(id) + " ssid " + encode_ssid(ssid)), "set Wi-Fi network name");
        if (security == Security::Open)
            require_ok(command("SET_NETWORK " + QByteArray::number(id) + " key_mgmt NONE"), "set open-network security");
        else {
            require_ok(command("SET_NETWORK " + QByteArray::number(id) + " key_mgmt WPA-PSK"), "set WPA security");
            require_ok(command("SET_NETWORK " + QByteArray::number(id) + " psk " + encode_password(password)), "set WPA password");
        }
        require_ok(command("ENABLE_NETWORK " + QByteArray::number(id)), "enable Wi-Fi network");
        require_ok(command("SELECT_NETWORK " + QByteArray::number(id)), "select Wi-Fi network");
        wait_connected(ssid, environment_milliseconds("INKLINE_WIFI_CONNECT_TIMEOUT_MS", timeout_ms));
        // A new network is the only connect path that persists data. Do this
        // once, after association succeeds, so bad passwords do not reach flash.
        require_ok(command("SAVE_CONFIG"), "save Wi-Fi network"); saved = true;
    } catch (...) {
        if (!saved) { try { command("REMOVE_NETWORK " + QByteArray::number(id)); } catch (...) {} }
        throw;
    }
}

void Client::disconnect() const { require_ok(command("DISCONNECT"), "disconnect Wi-Fi"); }

void Client::forget(const QString &ssid) const {
    const auto items = parse_networks({}, command("LIST_NETWORKS"), status());
    std::vector<int> ids;
    for (const auto &item : items) if (item.ssid == ssid && item.saved_id >= 0) ids.push_back(item.saved_id);
    if (ids.empty()) throw failure(QString("%1 is not a saved network.").arg(ssid));
    for (const int id : ids) require_ok(command("REMOVE_NETWORK " + QByteArray::number(id)), "remove Wi-Fi network");
    // Forget is an explicit persistent action and performs one config write.
    require_ok(command("SAVE_CONFIG"), "save removed Wi-Fi network");
}

QString Client::security_name(Security value) {
    if (value == Security::Open) return "open";
    if (value == Security::Personal) return "WPA personal";
    return "unsupported";
}
}
