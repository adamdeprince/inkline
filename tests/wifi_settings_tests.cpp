#include "rmt/wifi_settings.hpp"
#include "rmt/settings_navigation.hpp"

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)
void write(const QString &path, const QByteArray &data) { QFile file(path); CHECK(file.open(QIODevice::WriteOnly)); CHECK(file.write(data) == data.size()); }
QByteArray read(const QString &path) { QFile file(path); if (!file.open(QIODevice::ReadOnly)) return {}; return file.readAll(); }
void pump(int milliseconds = 100) { QElapsedTimer timer; timer.start(); while (timer.elapsed() < milliseconds) { QCoreApplication::processEvents(); QThread::msleep(5); } }
rmt::MappedInput key(int value, const QString &text = {}) { rmt::MappedInput event; event.type = QEvent::KeyPress; event.action = rmt::InputAction::Send; event.key = value; event.text = text; return event; }

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv); QTemporaryDir temp; CHECK(temp.isValid());
    const auto helper = temp.filePath("inkline-wifi");
    write(helper,
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> \"$(dirname \"$0\")/arguments\"\n"
        "case \" $* \" in\n"
        "  *' list '*) printf '%s\\n' '[{\"ssid\":\"Saved\",\"signal\":-40,\"security\":\"WPA personal\",\"saved_id\":0,\"current\":true},{\"ssid\":\"Cafe\",\"signal\":-51,\"security\":\"WPA personal\",\"saved_id\":-1,\"current\":false},{\"ssid\":\"Library\",\"signal\":-65,\"security\":\"open\",\"saved_id\":-1,\"current\":false}]' ;;\n"
        "  *' connect '*) IFS= read -r password || :; printf '%s' \"$password\" > \"$(dirname \"$0\")/secret\"; printf '%s\\n' '{\"ok\":true}' ;;\n"
        "esac\n");
    CHECK(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    int changes = 0; rmt::WifiSettings wifi([&] { ++changes; }, temp.path());
    QImage image(1000, 750, QImage::Format_RGB32); image.fill(Qt::white);
    auto paint = [&] { QPainter painter(&image); wifi.paint(painter, QRectF(0, 0, 1000, 750)); };
    wifi.open(); for (int i = 0; i < 50 && wifi.busy(); ++i) pump(20); CHECK(wifi.network_count() == 3); paint();
    const auto screenshots = qEnvironmentVariable("INKLINE_TEST_IMAGES");
    if (!screenshots.isEmpty()) CHECK(image.save(screenshots + "/wifi-settings.png"));
    CHECK(wifi.click(QPointF(300, 200)) == rmt::WifiSettings::Stay); // Cafe
    CHECK(wifi.click(QPointF(500, 643)) == rmt::WifiSettings::Stay); // Connect
    for (const QChar c : QString("correct horse")) wifi.key(key(c.unicode(), QString(c)));
    wifi.key(key(Qt::Key_Tab)); wifi.key(key(Qt::Key_Return));
    for (int i = 0; i < 100 && wifi.busy(); ++i) pump(20);
    pump(100); CHECK(read(temp.filePath("secret")) == QByteArray("correct horse"));
    const auto arguments = read(temp.filePath("arguments"));
    CHECK(arguments.contains("connect --json --password-stdin Cafe"));
    CHECK(!arguments.contains("correct horse"));
    CHECK(changes > 0); wifi.close();
    const rmt::WifiSettings::Result destinations[] = {rmt::WifiSettings::Main, rmt::WifiSettings::Shortcuts, rmt::WifiSettings::Back, rmt::WifiSettings::Stay, rmt::WifiSettings::Done};
    for (int i = 0; i < 5; ++i) {
        wifi.open(); for (int j = 0; j < 50 && wifi.busy(); ++j) pump(20); paint();
        CHECK(wifi.click(rmt::SettingsNavigation::button(QRectF(0, 0, 1000, 750), i).center()) == destinations[i]);
    }
    wifi.close();
    std::puts("Wi-Fi Settings scan, selection, RAM password, and private stdin passed.");
}
