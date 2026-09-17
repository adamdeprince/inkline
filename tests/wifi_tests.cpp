#include "rmt/wifi.hpp"

#include <QFile>
#include <QTemporaryDir>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

int main() {
    using namespace rmt::wifi;
    const auto state = Client::parse_status("wpa_state=COMPLETED\nssid=Café\nid=2\nip_address=192.0.2.4\n");
    CHECK(state.state == "COMPLETED" && state.ssid == QString::fromUtf8("Café") && state.saved_id == 2);
    const QByteArray scans =
        "bssid / frequency / signal level / flags / ssid\n"
        "aa\t2412\t-70\t[WPA2-PSK-CCMP][ESS]\tCafé\n"
        "bb\t5180\t-45\t[WPA2-PSK-CCMP][ESS]\tCafé\n"
        "cc\t2412\t-55\t[ESS]\tLibrary\n"
        "dd\t2412\t-60\t[WPA2-EAP-CCMP][ESS]\tOffice\n";
    const QByteArray saved = "network id / ssid / bssid / flags\n2\tCafé\tany\t[CURRENT]\n7\tHome hidden\tany\t[DISABLED]\n";
    const auto networks = Client::parse_networks(scans, saved, state);
    CHECK(networks.size() == 4 && networks[0].ssid == QString::fromUtf8("Café") && networks[0].signal == -45);
    CHECK(networks[0].current && networks[0].saved_id == 2 && networks[0].security == Security::Personal);
    CHECK(networks[1].ssid == "Home hidden" && networks[1].saved_id == 7);
    CHECK(networks[2].security == Security::Open && networks[3].security == Security::Unsupported);
    CHECK(Client::encode_ssid(QString::fromUtf8("Café")) == "436166c3a9");
    CHECK(Client::encode_password("password\"\\safe") == "\"password\\\"\\\\safe\"");

    const QByteArray socket_path = "/tmp/inkline-wifi-test-" + QByteArray::number(::getpid());
    ::unlink(socket_path.constData());
    const int server = ::socket(AF_UNIX, SOCK_DGRAM, 0); CHECK(server >= 0);
    sockaddr_un address{}; address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, socket_path.constData(), size_t(socket_path.size() + 1));
#ifdef __APPLE__
    address.sun_len = uint8_t(offsetof(sockaddr_un, sun_path) + socket_path.size() + 1);
#endif
    if (::bind(server, reinterpret_cast<sockaddr *>(&address), socklen_t(offsetof(sockaddr_un, sun_path) + socket_path.size() + 1)) != 0) {
        if (errno == EPERM) {
            ::close(server); ::unlink(socket_path.constData());
            std::puts("Wi-Fi parsing and secret encoding passed; sandbox does not permit a local Unix datagram socket.");
            return 0;
        }
        CHECK(false);
    }
    std::vector<QByteArray> commands;
    std::thread worker([&] {
        for (int i = 0; i < 12; ++i) {
            char buffer[4096]; sockaddr_un peer{}; socklen_t length = sizeof(peer);
            const auto bytes = ::recvfrom(server, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&peer), &length);
            CHECK(bytes > 0); const QByteArray command(buffer, int(bytes)); commands.push_back(command);
            const QByteArray reply = command == "ADD_NETWORK" ? "7\n" :
                command == "LIST_NETWORKS" ? "network id / ssid / bssid / flags\n3\tHome\tany\t[CURRENT]\n" :
                command == "STATUS" ? "wpa_state=COMPLETED\nssid=Home\nid=3\n" : "OK\n";
            CHECK(::sendto(server, reply.constData(), size_t(reply.size()), 0, reinterpret_cast<sockaddr *>(&peer), length) == reply.size());
        }
    });
    Client client(QString::fromUtf8(socket_path));
    client.connect_new(QString::fromUtf8("Café"), Security::Personal, "password\"\\safe", 0);
    client.connect_saved(3, "Home", 0);
    client.forget("Home");
    worker.join(); ::close(server); ::unlink(socket_path.constData());
    CHECK(commands.size() == 12);
    CHECK(commands[1] == "SET_NETWORK 7 ssid 436166c3a9");
    CHECK(commands[3] == "SET_NETWORK 7 psk \"password\\\"\\\\safe\"");
    CHECK(commands[6] == "SAVE_CONFIG");
    CHECK(commands[7] == "SELECT_NETWORK 3"); // A saved-network switch performs no SAVE_CONFIG.
    CHECK(commands[8] == "LIST_NETWORKS" && commands[9] == "STATUS");
    CHECK(commands[10] == "REMOVE_NETWORK 3" && commands[11] == "SAVE_CONFIG");
    std::puts("Wi-Fi parsing, private control socket, secret transport, and bounded saves passed.");
}
