#include "rmt/battery.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)
void write(const QString &path, const QByteArray &value) {
    QFile file(path); CHECK(file.open(QIODevice::WriteOnly)); CHECK(file.write(value) == value.size());
}
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QTemporaryDir temporary; CHECK(temporary.isValid());
    const auto mains = temporary.filePath("usb"); CHECK(QDir().mkpath(mains));
    write(mains + "/type", "USB\n"); write(mains + "/capacity", "100\n");
    const auto battery = temporary.filePath("max77818_battery"); CHECK(QDir().mkpath(battery));
    write(battery + "/type", "Battery\n"); write(battery + "/present", "1\n");
    write(battery + "/capacity", "73\n"); write(battery + "/status", "Charging\n");
    const auto info = rmt::read_battery(temporary.path());
    CHECK(info.available() && info.percent == 73 && info.percentage() == "73%");
    CHECK(info.compact() == "Battery 73% · charging");
    CHECK(info.report() == "Battery: 73%\nStatus: Charging");
    write(battery + "/present", "0\n");
    const auto fallback = rmt::read_battery(temporary.path());
    CHECK(fallback.percent == 100 && fallback.compact() == "Battery 100%");
    CHECK(!rmt::read_battery(temporary.filePath("missing")).available());
    const auto modem = temporary.filePath("modem.json"), settings = temporary.filePath("settings.json");
    CHECK(rmt::read_modem(modem, settings).compact() == "Modem off");
    write(modem, "{\"selected\":true,\"policy\":\"auto\",\"state\":\"idle\",\"number\":\"#777\"}");
    CHECK(rmt::read_modem(modem, settings).compact() == "Modem auto · idle");
    write(modem, "{\"selected\":true,\"policy\":\"on\",\"state\":\"dialing\",\"call_number\":\"#777\"}");
    write(settings, "{\"number\":\"*99#\",\"idle_seconds\":15}");
    const auto dialing = rmt::read_modem(modem, settings);
    CHECK(dialing.compact() == "Modem dialing" && dialing.number == "*99#" && dialing.call_number == "#777");
    CHECK(dialing.idle_seconds == 15);
    write(modem, "{\"selected\":true,\"policy\":\"auto\",\"state\":\"online\",\"connections\":2}");
    CHECK(rmt::read_modem(modem, settings).compact() == "Modem connected");
    CHECK(rmt::read_modem(modem, settings).connections == 2);
    const auto radioPath = temporary.filePath("radio.json");
    qputenv("INKLINE_GOTENNA_STATUS", radioPath.toUtf8());
    qputenv("INKLINE_GOTENNA_SETTINGS", temporary.filePath("missing-radio-settings.json").toUtf8());
    write(radioPath, R"({"state":"up","peers":[
        {"gid":1,"name":"same-name","dnsName":"radio-000000000001.mesh","ipv4":"10.77.1.2","ipv6":"fd77::1"},
        {"gid":2,"name":"same-name","ipv4":"10.77.1.2","ipv6":"fd77::2"}]})");
    const auto radio = rmt::read_radio();
    CHECK(radio.peers.contains("radio-000000000001.mesh  fd77::1"));
    CHECK(radio.peers.contains("radio-000000000002.mesh  fd77::2"));
    CHECK(!radio.peers.contains("same-name.mesh") && !radio.peers.contains("10.77.1.2"));
    std::puts("Battery: sysfs selection, percentage, status and fallback passed.");
}
