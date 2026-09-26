#include "rmt/usb_tools.hpp"
#include "rmt/settings_navigation.hpp"
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QTemporaryDir>
#include <QThread>
#include <cstdio>
#include <cstdlib>

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)
void pump(int ms = 100) {
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < ms) { QCoreApplication::processEvents(); QThread::msleep(5); }
}
void write(const QString &path, const QByteArray &data) {
    QFile f(path); CHECK(f.open(QIODevice::WriteOnly)); CHECK(f.write(data) == data.size());
}
QByteArray read(const QString &path) { QFile f(path); if (!f.open(QIODevice::ReadOnly)) return {}; return f.readAll(); }
rmt::MappedInput event(int key, const QString &text = {}, Qt::KeyboardModifiers modifiers = {}) {
    rmt::MappedInput e; e.action = rmt::InputAction::Send; e.type = QEvent::KeyPress; e.key = key; e.text = text; e.modifiers = modifiers; return e;
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    QTemporaryDir temp; CHECK(temp.isValid()); QObject owner;
    rmt::Preferences prefs(temp.filePath("settings.ini")); rmt::Clipboard clipboard;
    write(temp.filePath("inkline-usb"), "#!/bin/sh\nprintf 'keyboard\\n'\n");
    write(temp.filePath("keyboard-send"), "#!/bin/sh\ncd -- \"$(dirname -- \"$0\")\"\nprintf '%s\\n' \"$*\" >> arguments\nexec python3 -B fake.py \"$@\"\n");
    write(temp.filePath("fake.py"),
          "import json,sys\nprint('{\"ready\":true}',flush=True)\n"
          "for line in sys.stdin:\n obj=json.loads(line)\n"
          " with open('traffic','a',encoding='utf8') as f:f.write(line)\n print('{\"ok\":true}',flush=True)\n");
    const auto draft = temp.filePath(".draft");
    int changes = 0;
    rmt::UsbTools usb(owner, prefs, clipboard, [&] { ++changes; }, temp.path(), draft);
    QImage image(1000, 750, QImage::Format_RGB32); image.fill(Qt::white);
    auto paint = [&] { QPainter p(&image); usb.paint(p, QRectF(0, 0, 1000, 750)); };

    usb.open(); pump(); paint();
    const auto screenshots = qEnvironmentVariable("INKLINE_TEST_IMAGES");
    if (!screenshots.isEmpty()) CHECK(image.save(screenshots + "/usb-settings.png"));
    for (int i = 0; i < 8; ++i) usb.key(event(Qt::Key_Tab));
    usb.key(event(Qt::Key_Return)); CHECK(prefs.usb_profile() == 3);
    CHECK(!QFile::exists(temp.filePath("settings.ini")));
    usb.key(event(Qt::Key_Tab)); usb.key(event(Qt::Key_Tab)); usb.key(event(Qt::Key_Return));
    CHECK(usb.typewriter());
    for (int i = 0; i < 50 && !usb.transmitting(); ++i) pump();
    CHECK(usb.transmitting());

    usb.set_method(rmt::InputMethod::Romaji);
    usb.key(event(Qt::Key_K, "k")); pump(); CHECK(usb.document().isEmpty());
    usb.key(event(Qt::Key_A, "a")); pump(); CHECK(usb.document() == QString::fromUtf8("か"));
    usb.set_method(rmt::InputMethod::Off);
    clipboard.set("你好😀"); usb.clipboard(rmt::InputAction::Paste); pump();
    CHECK(usb.document() == QString::fromUtf8("か你好😀"));
    CHECK(!QFile::exists(draft)); // Editing and USB acknowledgements do not touch the document store.
    paint();
    if (!screenshots.isEmpty()) CHECK(image.save(screenshots + "/typewriter.png"));

    usb.key(event(Qt::Key_Backspace)); pump(); CHECK(usb.document() == QString::fromUtf8("か你好"));
    usb.key(event(Qt::Key_A, "", Qt::ControlModifier));
    usb.clipboard(rmt::InputAction::Copy); CHECK(clipboard.text() == QByteArray("か你好"));
    usb.key(event(Qt::Key_Escape)); pump(); CHECK(!usb.transmitting());
    paint();
    if (!screenshots.isEmpty()) CHECK(image.save(screenshots + "/typewriter-paused.png"));
    const auto sent = read(temp.filePath("traffic"));
    usb.insert(" stays in RAM"); pump();
    CHECK(usb.document().endsWith(" stays in RAM"));
    CHECK(read(temp.filePath("traffic")) == sent);
    CHECK(!QFile::exists(draft));

    // Files & send: arbitrary extensions, explicit Save, selectable bulk speed.
    paint(); CHECK(usb.click(QPointF(70, 640)) == rmt::UsbTools::Stay);
    paint(); if (!screenshots.isEmpty()) CHECK(image.save(screenshots + "/typewriter-files.png"));
    const auto named = temp.filePath("notes.any-name");
    usb.key(event(Qt::Key_U, "", Qt::ControlModifier));
    usb.key(event(Qt::Key_X, named));
    usb.key(event(Qt::Key_Tab)); usb.key(event(Qt::Key_Tab)); usb.key(event(Qt::Key_Return));
    CHECK(read(named) == usb.document().toUtf8());
    const auto saved = read(named);
    usb.click(QPointF(900, 640)); // Back to editor.
    usb.insert(" unsaved"); CHECK(read(named) == saved);
    usb.persist(); CHECK(read(named) == usb.document().toUtf8());

    paint(); usb.click(QPointF(70, 640));
    usb.click(QPointF(70, 350)); // 5 cps.
    usb.click(QPointF(500, 445));
    for (int i = 0; i < 100 && usb.bulk_sending(); ++i) pump(20);
    CHECK(!usb.bulk_sending()); CHECK(usb.transmitting());
    CHECK(read(temp.filePath("arguments")).contains("--cps 5"));

    // Loading reads UTF-8 without filtering the filename extension.
    const auto source = temp.filePath("loaded.binary-looking"); write(source, "line one\nline two\n");
    usb.click(QPointF(100, 150));
    usb.key(event(Qt::Key_U, "", Qt::ControlModifier)); usb.key(event(Qt::Key_X, source));
    usb.click(QPointF(100, 240));
    CHECK(usb.document() == "line one\nline two\n"); CHECK(!usb.dirty());

    usb.click(QPointF(900, 640)); usb.insert("exit save");
    CHECK(read(source) == QByteArray("line one\nline two\n"));
    usb.persist(); CHECK(read(source) == usb.document().toUtf8());
    usb.quiesce(); usb.close(); CHECK(!usb.typewriter()); CHECK(changes > 0);
    CHECK(!QFile::exists(temp.filePath("settings.ini")));
    prefs.persist(); CHECK(rmt::Preferences(temp.filePath("settings.ini")).usb_profile() == 3);

    // A new untitled document gets its hidden name only at normal shutdown.
    rmt::UsbTools recovery(owner, prefs, clipboard, [] {}, temp.path(), draft);
    recovery.open(); pump();
    for (int i = 0; i < 10; ++i) recovery.key(event(Qt::Key_Tab));
    recovery.key(event(Qt::Key_Return)); recovery.pause(); recovery.insert("hidden recovery");
    CHECK(!QFile::exists(draft)); recovery.persist(); CHECK(read(draft) == QByteArray("hidden recovery"));
    rmt::UsbTools restored(owner, prefs, clipboard, [] {}, temp.path(), draft);
    CHECK(restored.document().isEmpty()); // Recovery text is not resident until Typewriter is opened.
    restored.open(); pump();
    for (int i = 0; i < 10; ++i) restored.key(event(Qt::Key_Tab));
    restored.key(event(Qt::Key_Return));
    CHECK(restored.document() == "hidden recovery"); CHECK(restored.dirty());
    restored.close();
    write(temp.filePath("inkline-usb"), "#!/bin/sh\ncd -- \"$(dirname -- \"$0\")\"\nif [ \"$1\" = state ]; then cat mode; else printf '%s\\n' \"$*\" >> actions; fi\n");
    write(temp.filePath("mode"), "network\n");
    const auto modem_status = temp.filePath("modem.json");
    qputenv("INKLINE_MODEM_STATUS", modem_status.toUtf8());
    qputenv("INKLINE_MODEM_SETTINGS", temp.filePath("missing.json").toUtf8());
    write(modem_status, "{\"selected\":true,\"policy\":\"off\",\"number\":\"#777\"}");
    rmt::UsbTools modem(owner, prefs, clipboard, [] {}, temp.path(), temp.filePath(".modem-draft"));
    QImage settings(1040, 1060, QImage::Format_RGB32);
    auto modem_paint = [&] { QPainter p(&settings); modem.paint(p, QRectF(0, 0, 1040, 1060)); };
    modem.open(); pump(); modem_paint();
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-network.png"));
    CHECK(read(temp.filePath("actions")).isEmpty()); // Opening settings never dials.
    modem.click(QPointF(500, 400)); pump(); // Hidden modem controls are inert in Network.
    CHECK(read(temp.filePath("actions")).isEmpty());
    write(temp.filePath("mode"), "modem\n");
    modem.click(QPointF(720, 110)); pump(); modem_paint();
    CHECK(read(temp.filePath("actions")) == "modem\n");
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-modem-off.png"));
    modem.click(QPointF(500, 400)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("modem-policy on #777 0\n"));
    modem.click(QPointF(200, 285));
    modem.key(event(Qt::Key_U, "", Qt::ControlModifier)); modem.key(event(Qt::Key_NumberSign, "*99#"));
    modem.key(event(Qt::Key_Return)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("modem-settings *99# 0\n"));
    write(modem_status, "{\"selected\":true,\"policy\":\"auto\",\"state\":\"online\",\"number\":\"*99#\",\"call_number\":\"#777\",\"connections\":2,\"connected_seconds\":47}");
    modem.open(); pump(); modem_paint();
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-modem-auto.png"));
    modem.click(QPointF(860, 400)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("modem-policy auto *99# 0\n"));
    const auto before_drag = read(temp.filePath("actions"));
    CHECK(modem.begin_drag(QPointF(40, 504)));
    for (int x = 90; x <= 900; x += 90) modem.drag(QPointF(x, 504));
    pump(1100); // Status polling cannot commit a partial drag.
    CHECK(read(temp.filePath("actions")) == before_drag);
    modem.cancel_drag(); pump();
    CHECK(read(temp.filePath("actions")) == before_drag);
    CHECK(modem.begin_drag(QPointF(40, 504)));
    modem.drag(QPointF(1000, 504));
    CHECK(read(temp.filePath("actions")) == before_drag);
    modem.end_drag(QPointF(1000, 504)); pump();
    CHECK(read(temp.filePath("actions")) == before_drag + "modem-settings *99# 300\n");
    modem.key(event(Qt::Key_Home)); modem.key(event(Qt::Key_Right)); modem.key(event(Qt::Key_Right));
    const auto before_keys = read(temp.filePath("actions")); pump(100);
    CHECK(read(temp.filePath("actions")) == before_keys); pump(800);
    CHECK(read(temp.filePath("actions")).endsWith("modem-settings *99# 30\n"));
    write(temp.filePath("proxy.json"), "{\"wifi_ip\":\"10.26.12.142\",\"proxy_port\":1080,\"sharing_active\":true}");
    qputenv("INKLINE_PROXY_STATUS", temp.filePath("proxy.json").toUtf8());
    modem.open(); pump(); modem_paint();
    modem.click(QPointF(950, 745)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("modem-share on\n"));
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-modem-sharing.png"));
    CHECK(modem.click(QPointF(990, 1010)) == rmt::UsbTools::Done);
    write(temp.filePath("mode"), "keyboard\n");
    modem.open(); pump(); modem_paint();
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-send-keyboard.png"));
    const auto actions = read(temp.filePath("actions"));
    modem.click(QPointF(500, 400)); pump();
    CHECK(read(temp.filePath("actions")) == actions); // Hidden policy controls cannot dial.
    modem.close();
    // The new transport shares the navigation and never opens a radio on entry.
    write(temp.filePath("mode"), "gotenna\n");
    qputenv("INKLINE_GOTENNA_STATUS", temp.filePath("radio-status.json").toUtf8());
    qputenv("INKLINE_GOTENNA_SETTINGS", temp.filePath("radio-profile.json").toUtf8());
    // A new tablet needs no saved profile or shared credential to connect.
    QFile::remove(temp.filePath("radio-profile.json"));
    write(temp.filePath("radio-status.json"), "{\"state\":\"off\",\"peers\":[]}");
    const auto before_radio = read(temp.filePath("actions"));
    modem.open(); pump(); modem_paint();
    CHECK(read(temp.filePath("actions")) == before_radio);
    modem.click(QPointF(500, 390)); pump(); // Public-channel description is not a key editor.
    CHECK(read(temp.filePath("actions")) == before_radio);
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-gotenna.png"));
    modem.click(QPointF(500, 470)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("gotenna-connect\n"));
    modem.click(QPointF(900, 470)); pump();
    CHECK(read(temp.filePath("actions")).endsWith("gotenna-disconnect\n"));
    // Render the preferred address and the peer's unambiguous mesh name.
    write(temp.filePath("radio-profile.json"), R"({"nodeName":"remarkable-ba3d72e9808a","gid":204773083676810})");
    write(temp.filePath("radio-status.json"), R"({"state":"up","ipv4":"10.77.195.6","ipv6":"fd0b:faaf:cf8::ba3d:72e9:808a","peers":[{"gid":21672118446404,"name":"naamah","dnsName":"naamah.mesh","ipv4":"10.77.104.201","ipv6":"fd0b:faaf:cf8::13b5:eeeb:e944"}]})");
    modem.close(); modem.open(); pump(); modem_paint();
    if (!screenshots.isEmpty()) CHECK(settings.save(screenshots + "/usb-gotenna-ipv6.png"));
    const rmt::UsbTools::Result destinations[] = {rmt::UsbTools::Main, rmt::UsbTools::Back, rmt::UsbTools::Stay, rmt::UsbTools::Next, rmt::UsbTools::Done};
    for (int i = 0; i < 5; ++i) {
        modem.open(); pump(); modem_paint();
        CHECK(modem.click(rmt::SettingsNavigation::button(QRectF(0, 0, 1040, 1060), i).center()) == destinations[i]);
    }
    modem.close();
    std::puts("USB: mode-specific controls, dial number, policies, close button and Typewriter passed.");
}
