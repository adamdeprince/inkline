#include "rmt/view.hpp"
#include "rmt/settings_navigation.hpp"
#include "rmt/caps_leds.hpp"
#include "rmt/battery.hpp"
#include "rmt/clipboard.hpp"
#include "rmt/input_method.hpp"
#include "rmt/input.hpp"
#include "rmt/keyboard.hpp"
#include "rmt/mouse.hpp"
#include "rmt/preferences.hpp"
#include "rmt/pty.hpp"
#include "rmt/renderer.hpp"
#include "rmt/stream.hpp"
#include "rmt/unicode_keyboard.hpp"
#include "rmt/shortcut_settings.hpp"
#include "rmt/usb_tools.hpp"
#include "rmt/wifi_settings.hpp"
#include "rmt/legal_notices.hpp"
#include <QCoreApplication>
#include <QFocusEvent>
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QImageReader>
#include <QLibrary>
#include <QMouseEvent>
#include <QStandardPaths>
#include <QTouchEvent>
#include <QTabletEvent>
#include <QWheelEvent>
#include <QLineF>
#include <cmath>
#include <QSocketNotifier>
#include <QTimer>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <unistd.h>

namespace rmt {
namespace {
constexpr int margin = 12, footer = 60;
bool low_memory() {
#ifdef __linux__
    // procfs is RAM-backed. No cache or telemetry is written to the tablet.
    if (FILE *input = std::fopen("/proc/meminfo", "r")) {
        char line[256]; unsigned long long available = 0; bool low = false;
        while (std::fgets(line, sizeof(line), input)) {
            if (std::sscanf(line, "MemAvailable: %llu kB", &available) == 1) { low = available < 64 * 1024; break; }
        }
        std::fclose(input); return low;
    }
#endif
    return false;
}
using Core = std::unique_ptr<RmtCore, decltype(&rmt_core_free)>;
Core make_core() {
    auto options = rmt_core_defaults();
    options.memory_bytes = 64 * 1024 * 1024;
    options.image_bytes = 16 * 1024 * 1024;
    options.scrollback_bytes = 0;
    options.scrollback_lines = 0;
    Core core(rmt_core_new(80, 24, &options), rmt_core_free);
    if (!core) throw std::runtime_error("Cannot allocate another terminal");
    GhosttyColorRgb foreground{0, 0, 0}, background{255, 255, 255};
    ghostty_terminal_set(rmt_core_terminal(core.get()), GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &foreground);
    ghostty_terminal_set(rmt_core_terminal(core.get()), GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &background);
    return core;
}
class Session final : public QObject {
public:
    Session(QObject *parent, int pixels, Clipboard &clipboard, std::function<void(bool)> changed,
            std::function<void(Session *)> exited, std::function<void(QString)> error)
        : QObject(parent), core_(make_core()), renderer_(*core_, pixels),
          keyboard_(*core_), mouse_(*core_), selection_(rmt_core_terminal(core_.get())), clipboard_(clipboard), stream_(*core_, [this](sixel::Bitmap &&b) { renderer_.sixel(std::move(b)); }),
          changed_(std::move(changed)), exited_(std::move(exited)), error_(std::move(error)) {
        stream_.set_control_handler([this](std::string_view c) { renderer_.control(c); });
        auto terminal = rmt_core_terminal(core_.get());
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_USERDATA, this);
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_WRITE_PTY, reinterpret_cast<const void *>(reply));
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_SIZE, reinterpret_cast<const void *>(size_report));
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE, reinterpret_cast<const void *>(clipboard_write));
        ghostty_terminal_set(terminal, GHOSTTY_TERMINAL_OPT_CLIPBOARD_READ, reinterpret_cast<const void *>(clipboard_read));
        connect(&reap_, &QTimer::timeout, this, [this] { guarded([this] {
            if (pty_ && pty_->poll_exit()) { reap_.stop(); exited_(this); }
        }); });
    }
    void start(int number, int open_terminals, bool demo, const std::vector<std::string> &command, bool caps_control) {
        welcome(number, open_terminals, caps_control);
        if (demo) {
            stream_.write("\033[1mText, kitty graphics, and sixel\033[0m\r\n\r\n");
            stream_.write("\033_Ga=T,f=32,s=1,v=1,c=12,r=4,i=1;/wAA/w==\033\\\r\n");
            stream_.write("\033P0;1q\"1;1;160;60#0;2;0;0;0#0!160~-!160~-!160~-!160~-!160~-!160~-!160~-!160~-!160~-!160~\033\\\r\n");
            stream_.write("Graphics stay in RAM. Each terminal keeps its own shell and history.\r\n");
            return;
        }
        auto shell = command;
        if (shell.empty()) {
            const char *path = std::getenv("SHELL");
            if (!path || path[0] != '/' || access(path, X_OK) != 0) path = "/bin/sh";
            shell = {path, "-i"};
        }
        pty_ = std::make_unique<Pty>(shell, renderer_.cols(), renderer_.rows());
        resize_pty();
        reader_ = std::make_unique<QSocketNotifier>(pty_->fd(), QSocketNotifier::Read, this);
        writer_ = std::make_unique<QSocketNotifier>(pty_->fd(), QSocketNotifier::Write, this);
        writer_->setEnabled(false);
        connect(reader_.get(), &QSocketNotifier::activated, this, [this] { guarded([this] { read(); }); });
        connect(writer_.get(), &QSocketNotifier::activated, this, [this] { guarded([this] {
            pty_->flush(); writer_->setEnabled(pty_->pending_bytes() != 0);
        }); });
        reap_.start(250);
    }
    void welcome(int number, int open_terminals, bool caps_control) {
        // Decode the installed asset once; scaled pixels and inline transport
        // stay in RAM. An implicit kitty ID avoids client image-ID collisions.
        static const QImage logo = [] {
            QImageReader reader(QCoreApplication::applicationDirPath() + "/assets/goblin.png");
            reader.setScaledSize(QSize(64, 64));
            return reader.read();
        }();
        int column = 1;
        if (!logo.isNull()) {
            const int side = std::min(64, 2 * renderer_.cell_height());
            const auto pixels = logo.scaled(side, side, Qt::KeepAspectRatio, Qt::SmoothTransformation)
                                   .convertToFormat(QImage::Format_RGBA8888);
            const auto bytes = QByteArray(reinterpret_cast<const char *>(pixels.constBits()), pixels.sizeInBytes()).toBase64();
            for (qsizetype offset = 0; offset < bytes.size(); offset += 4096) {
                const auto chunk = bytes.mid(offset, 4096);
                const bool more = offset + chunk.size() < bytes.size();
                const auto header = offset == 0
                    ? QString("\033_Ga=T,t=d,f=32,s=%1,v=%2,C=1,q=2,m=%3;").arg(pixels.width()).arg(pixels.height()).arg(int(more)).toLatin1()
                    : QString("\033_Gm=%1;").arg(int(more)).toLatin1();
                const auto data = header + chunk + "\033\\";
                stream_.write({data.constData(), size_t(data.size())});
            }
            column += (side + renderer_.cell_width() - 1) / renderer_.cell_width() + 1;
        }
        const auto banner = QString(
            "\033[%1G\033[1mInkline %2 | Slot %3 (%4 open)\033[0m\r\n"
            "\033[%1GOpt + 1-0: F1-F10\r\n"
            "Hold right Alt/Opt:\r\n"
            "  Tab: Esc   Up/Down: PgUp/PgDn\r\n"
            "  Left/Right or 1-9: terminals   Space: Settings\r\n"
            "  Backspace: quit (confirm)   C/V: copy/paste\r\n"
            "Pinch: text size   Drag finger/pen: select\r\n"
            "US Folio: right Alt/Opt + 0: +; minus: =; Shift+6: ^.\r\n"
            "Two fingers: sideways switches terminals; pinch changes size.\r\n"
            "Scrollback: disabled to conserve RAM.\r\n"
            "Left Alt+Space: Unicode keyboard.\r\n"
            "Opt+RightAlt+T: return; hold Opt+RightAlt+Backspace: emergency restart.\r\n"
            "Settings: bottom bar, input methods, display   Caps Lock: %5\r\n"
            "exit closes this terminal.\r\n\r\n")
            .arg(column).arg(QCoreApplication::applicationVersion()).arg(number).arg(open_terminals)
            .arg(caps_control ? "Control" : "Caps Lock").toUtf8();
        stream_.write({banner.constData(), size_t(banner.size())});
    }
    void layout(int width, int height) {
        renderer_.resize(width, height);
        mouse_.resize(width, height, renderer_.cell_width(), renderer_.cell_height());
        resize_pty();
    }
    QRect render() { return renderer_.render(); }
    const QImage &frame() const { return renderer_.image(); }
    void maintain(bool pressure) { renderer_.reclaim(pressure); }
    void hibernate() { if (!sleeping_) { renderer_.hibernate(); sleeping_ = true; } }
    void resume() { if (sleeping_) { renderer_.resume(); sleeping_ = false; } }
    InputMethod ime;
    void font_size(int pixels) { renderer_.set_font_size(pixels); }
    void text_darkness(int value) { renderer_.set_text_darkness(value); }
    void minimum_contrast(int value) { renderer_.set_minimum_contrast(value); }
    void key(const MappedInput &input) {
        const auto composed = ime.key(input);
        if (!composed.commit.isEmpty()) text_input(composed.commit);
        if (!composed.consumed) {
            auto event = input.event();
            const auto bytes = keyboard_.encode(event, input.caps_locked);
            const bool modifier = input.key == Qt::Key_Alt || input.key == Qt::Key_AltGr ||
                input.key == Qt::Key_Control || input.key == Qt::Key_Shift || input.key == Qt::Key_Meta;
            if (input.type == QEvent::KeyPress && !modifier && !bytes.empty()) {
                bottom(); interactive_response_ = true;
            }
            send(bytes);
        }
    }
    void bottom() {
        selection_.clear();
        GhosttyTerminalScrollViewport bottom{}; bottom.tag = GHOSTTY_SCROLL_VIEWPORT_BOTTOM;
        ghostty_terminal_scroll_viewport(rmt_core_terminal(core_.get()), bottom);
    }
    void text_input(const QByteArray &text) {
        if (text.isEmpty()) return;
        bottom(); interactive_response_ = true; send({text.constData(), size_t(text.size())}); changed_(true);
    }
    void select(const QPointF &point, bool begin) {
        const auto x = uint16_t(std::clamp(int(point.x()) / renderer_.cell_width(), 0, int(renderer_.cols()) - 1));
        const auto y = uint16_t(std::clamp(int(point.y()) / renderer_.cell_height(), 0, int(renderer_.rows()) - 1));
        if (begin) selection_.begin(x, y); else selection_.extend(x, y);
        changed_(true);
    }
    void selection_end(bool clear = false) { if (clear) selection_.clear(); else selection_.release(); changed_(true); }
    bool copy() {
        const auto text = selection_.text();
        if (!text) return false;
        if (!clipboard_.set(*text)) throw std::runtime_error("Cannot copy text to clipboard");
        return true;
    }
    void paste() {
        if (!pty_ || clipboard_.text().isEmpty()) return;
        if (pty_->pending_bytes() + size_t(clipboard_.text().size()) + 1024 > Pty::MAX_PENDING)
            throw std::runtime_error("Shell input queue is full; try pasting again shortly");
        ime.reset(); bottom(); interactive_response_ = true;
        if (clipboard_.paste(rmt_core_terminal(core_.get())) != GHOSTTY_SUCCESS)
            throw std::runtime_error("Cannot paste clipboard");
        changed_(true);
    }
    void send(std::string_view bytes) {
        if (!pty_ || bytes.empty()) return;
        if (!pty_->enqueue(bytes)) throw std::runtime_error("Shell input queue is full");
        writer_->setEnabled(pty_->pending_bytes() != 0);
    }
    bool mouse(Mouse::Action action, const QPointF &position, Qt::KeyboardModifiers modifiers) {
        const auto bytes = mouse_.encode(action, position, modifiers);
        if (bytes.empty()) return false;
        interactive_response_ = true;
        send(bytes);
        return true;
    }
    void scroll(int direction) {
        scroll_lines(direction * std::max(1, int(renderer_.rows()) - 2));
    }
    int cell_height() const { return renderer_.cell_height(); }
    void scroll_lines(int lines) {
        GhosttyTerminalScrollViewport delta{}; delta.tag = GHOSTTY_SCROLL_VIEWPORT_DELTA;
        delta.value.delta = lines;
        ghostty_terminal_scroll_viewport(rmt_core_terminal(core_.get()), delta);
        changed_(true);
    }
private:
    Core core_;
    Renderer renderer_;
    Keyboard keyboard_;
    Mouse mouse_;
    Selection selection_;
    Clipboard &clipboard_;
    Stream stream_;
    std::unique_ptr<Pty> pty_;
    std::unique_ptr<QSocketNotifier> reader_, writer_;
    QTimer reap_;
    std::function<void(bool)> changed_;
    std::function<void(Session *)> exited_;
    std::function<void(QString)> error_;
    bool interactive_response_ = false;
    bool sleeping_ = false;
    template<class F> void guarded(F work) { try { work(); } catch (const std::exception &e) { error_(QString::fromUtf8(e.what())); } }
    void resize_pty() {
        if (pty_) pty_->resize(renderer_.cols(), renderer_.rows(), renderer_.cols() * renderer_.cell_width(), renderer_.rows() * renderer_.cell_height());
    }
    void read() {
        char bytes[16384]; size_t received = 0;
        while (received < 256 * 1024) {
            const auto count = ::read(pty_->fd(), bytes, sizeof(bytes));
            if (count > 0) { stream_.write({bytes, size_t(count)}); received += size_t(count); }
            else if (count < 0 && errno == EINTR) continue;
            else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            else { reader_->setEnabled(false); break; }
        }
        if (received) {
            if (sleeping_) {
                renderer_.resume();
                renderer_.render();
                renderer_.hibernate();
            }
            maintain(false);
            const bool urgent = interactive_response_;
            interactive_response_ = false;
            changed_(urgent);
        }
    }
    static void reply(GhosttyTerminal, void *context, const uint8_t *bytes, size_t count) {
        auto *self = static_cast<Session *>(context);
        self->guarded([&] { self->send({reinterpret_cast<const char *>(bytes), count}); });
    }
    static void clipboard_write(GhosttyTerminal, void *context, const GhosttyClipboardWrite *request) {
        static_cast<Session *>(context)->clipboard_.write(request);
    }
    static void clipboard_read(GhosttyTerminal, void *context, const GhosttyClipboardRead *request) {
        auto *self = static_cast<Session *>(context);
        const bool ready = !self->pty_ || self->pty_->pending_bytes() + 2 * Clipboard::MAX_BYTES * 4 / 3 + 4096 <= Pty::MAX_PENDING;
        self->clipboard_.read(request, ready);
    }
    static bool size_report(GhosttyTerminal, void *context, GhosttySizeReportSize *size) {
        auto &r = static_cast<Session *>(context)->renderer_;
        *size = {r.rows(), r.cols(), uint32_t(r.cell_width()), uint32_t(r.cell_height())};
        return true;
    }
};
void font(QPainter &p, int pixels, bool bold = false) {
    QFont value("Noto Sans"); value.setPixelSize(pixels); value.setBold(bold); p.setFont(value);
}

struct UpdatePolicy {
    const char *name;
    const char *detail;
    int screen_mode;
    int interactive_ms;
    int output_ms;
};
constexpr std::array<UpdatePolicy, 5> update_policies{{
    {"Fast", "fast grayscale · least delay · more ghosting", 2, 0, 16},
    {"Balanced", "clear UI waveform · 32 ms output batching", 3, 4, 32},
    {"Crisp", "content waveform · cleanest grayscale · slower", 4, 12, 60},
    {"Mono", "black and white only · fast text · no image grays", 1, 0, 24},
    {"Saver", "clear UI waveform · fewer updates · 120 ms batching", 3, 40, 120},
}};
static_assert(update_policies.size() == Preferences::UPDATE_PROFILE_COUNT);

// Firmware 3.27's scene-graph plugin exports EPScreenModeItem but does not
// install a public header for it. Resolve the two stable Qt meta-object
// symbols at runtime so host builds remain portable and newer firmware can
// fall back to Qt's normal UI mode if the private item ever disappears.
class EpaperModeControl {
public:
    explicit EpaperModeControl(QQuickItem &parent) {
        if (QGuiApplication::platformName() != "epaper") return;
        library_.setFileName("/usr/lib/plugins/scenegraph/libqsgepaper.so");
        if (!library_.load()) return;
        const auto construct = reinterpret_cast<Construct>(library_.resolve("_ZN16EPScreenModeItemC1EP10QQuickItem"));
        set_mode_ = reinterpret_cast<SetMode>(library_.resolve("_ZN16EPScreenModeItem7setModeENS_4ModeE"));
        if (!construct || !set_mode_) { library_.unload(); set_mode_ = nullptr; return; }
        void *storage = ::operator new(64);
        try { construct(storage, &parent); }
        catch (...) { ::operator delete(storage); library_.unload(); set_mode_ = nullptr; throw; }
        item_ = static_cast<QQuickItem *>(storage);
        item_->setObjectName("inkline-epaper-mode");
        item_->setZ(100000);
    }
    ~EpaperModeControl() {
        delete item_;
        if (library_.isLoaded()) library_.unload();
    }
    EpaperModeControl(const EpaperModeControl &) = delete;
    EpaperModeControl &operator=(const EpaperModeControl &) = delete;
    void resize(const QSizeF &size) { if (item_) item_->setSize(size); }
    void set_mode(int mode) { if (item_) set_mode_(item_, mode); }
private:
    using Construct = void (*)(void *, QQuickItem *);
    using SetMode = void (*)(void *, int);
    QLibrary library_;
    QQuickItem *item_ = nullptr;
    SetMode set_mode_ = nullptr;
};
}

class TerminalView::Private {
public:
    enum class Overlay { None, Unicode, Settings, Shortcuts, Usb, Wifi, Licenses, Methods, Quit, Error };
    TerminalView &view;
    EpaperModeControl epaper;
    Preferences prefs;
    InputMapper input;
    CapsLeds leds;
    Clipboard clipboard;
    ShortcutSettings shortcuts;
    UsbTools usb;
    WifiSettings wifi;
    LegalNotices licenses;
    std::array<std::unique_ptr<Session>, TERMINALS> sessions;
    int active = 0, pixels, initial_pixels, selected = 0, darkness, contrast, update_policy;
    int unicode_category = UnicodeKeyboard::Letters, unicode_selected = 0, unicode_first_row = 0;
    int unicode_drag_row = 0;
    qreal unicode_drag_y = 0;
    QString unicode_hex;
    bool demo;
    bool sleep_indicator = false;
    std::vector<std::string> shell;
    QTimer repaint, toast, autoscroll, maintenance, battery_poll, modem_poll;
    BatteryInfo battery;
    ModemInfo modem;
    int slider_drag = -1, press_slider = 0;
    QString notice;
    bool pointer_down = false, dragging = false, text_drag = false, usb_drag = false, pen_down = false;
    int pen_session = -1;
    QPointF pen_position;
    Qt::KeyboardModifiers pen_modifiers;
    QPointF press_point, last_point;
    Overlay press_overlay = Overlay::None;
    enum class Gesture { None, Pending, Pinch, Scroll, Swipe };
    Gesture gesture = Gesture::None;
    int touch_id = -1, pinch_a = -1, pinch_b = -1, pinch_pixels = 26;
    qreal pinch_distance = 0;
    QPointF gesture_start, gesture_last;
    qreal scroll_remainder = 0;
    bool can_scroll = false;
    Overlay overlay = Overlay::None;
    Overlay unicode_return = Overlay::None, methods_return = Overlay::Settings;
    QString error;
    bool show_terminal = false;
    Private(TerminalView &v, int p, bool demonstration, const QString &path, std::vector<std::string> command)
        : view(v), epaper(v), prefs(path), shortcuts(v, clipboard), usb(v, prefs, clipboard, [&v] { v.update(); }), wifi([&v] { v.update(); }), pixels(p > 0 ? std::clamp(p, Preferences::MIN_FONT, Preferences::MAX_FONT) : prefs.font_pixels()), initial_pixels(pixels), darkness(prefs.text_darkness()),
          contrast(prefs.minimum_contrast()), update_policy(prefs.update_profile()), demo(demonstration), shell(std::move(command)) {
        input.set_caps_control(prefs.caps_control());
        battery = read_battery();
        modem = read_modem();
        repaint.setSingleShot(true);
        QObject::connect(&repaint, &QTimer::timeout, &view, [this] { guarded([this] { refresh(); }); });
        epaper.set_mode(update_policies[update_policy].screen_mode);
        toast.setSingleShot(true); toast.setInterval(1400);
        QObject::connect(&toast, &QTimer::timeout, &view, [this] { show_terminal = false; notice.clear(); view.update(); });
        autoscroll.setInterval(160);
        maintenance.setInterval(1000);
        QObject::connect(&maintenance, &QTimer::timeout, &view, [this] { guarded([this] {
            const bool pressure = low_memory();
            for (auto &session : sessions) if (session) session->maintain(pressure);
            if (pressure) schedule();
        }); });
        maintenance.start();
        // Hardware battery reads retain their one-minute cadence. Modem status
        // comes from RAM-backed files and needs a separate, faster timer.
        battery_poll.setInterval(60000);
        QObject::connect(&battery_poll, &QTimer::timeout, &view, [this] {
            const auto next = read_battery();
            if (next.percent == battery.percent && next.status == battery.status) return;
            battery = next;
            if (prefs.bottom_bar()) view.update(QRectF(0, view.height() - footer, view.width(), footer).toRect());
        });
        battery_poll.start();
        modem_poll.setInterval(1000);
        QObject::connect(&modem_poll, &QTimer::timeout, &view, [this] {
            const auto next = read_modem();
            if (next.compact() == modem.compact()) return;
            modem = next;
            if (prefs.bottom_bar()) view.update(QRectF(0, view.height() - footer, view.width(), footer).toRect());
        });
        modem_poll.start();
        QObject::connect(&autoscroll, &QTimer::timeout, &view, [this] { guarded([this] {
            if (!pointer_down || !text_drag || !dragging || !sessions[active]) return;
            const auto area = text_area();
            if (last_point.y() < area.top() || last_point.y() > area.bottom()) {
                sessions[active]->scroll(last_point.y() < area.top() ? -1 : 1);
                sessions[active]->select(last_point - QPointF(margin, margin), false);
            }
        }); });
    }
    template<class F> void guarded(F work) {
        try { work(); } catch (const std::exception &e) { usb.pause(); error = QString::fromUtf8(e.what()); overlay = Overlay::Error; view.update(); }
    }
    int count() const { return int(std::count_if(sessions.begin(), sessions.end(), [](const auto &s) { return bool(s); })); }
    QString terminal_label() const {
        int ordinal = 0;
        for (int i = 0; i <= active; ++i) if (sessions[i]) ++ordinal;
        auto label = QString("Terminal %1 / %2").arg(ordinal).arg(count());
        if (ordinal != active + 1) label += QString(" · slot %1").arg(active + 1);
        return label;
    }
    ~Private() {
        try { usb.persist(); }
        catch (const std::exception &e) { std::fprintf(stderr, "Inkline typewriter: %s\n", e.what()); }
        try {
            if (pixels != initial_pixels) prefs.set_font_pixels(pixels);
            prefs.persist();
        } catch (const std::exception &e) { std::fprintf(stderr, "Inkline: %s\n", e.what()); }
    }
    int ime_height() const { return prefs.input_method() == InputMethod::Off ? 0 : 104; }
    QRectF text_area() const { return {margin, margin, view.width() - 2 * margin, view.height() - 2 * margin - footer_height() - ime_height()}; }
    void zoom(int size) {
        size = std::clamp(size, Preferences::MIN_FONT, Preferences::MAX_FONT);
        if (pixels == size) return;
        pixels = size;
        for (auto &session : sessions) if (session) session->font_size(pixels);
        layout();
    }
    void set_darkness(int value) {
        value = std::clamp(value, 0, 100);
        if (darkness == value) return;
        darkness = value; prefs.set_text_darkness(value);
        for (auto &session : sessions) if (session) session->text_darkness(value);
        schedule(); view.update();
    }
    void slide_darkness(const QPointF &point) {
        const auto track = slider_track(5);
        set_darkness(int(std::lround(100 * (point.x() - track.left()) / track.width())));
    }
    void set_contrast(int value) {
        value = std::clamp(value, 0, 100);
        if (contrast == value) return;
        contrast = value; prefs.set_minimum_contrast(value);
        for (auto &session : sessions) if (session) session->minimum_contrast(value);
        schedule(); view.update();
    }
    void slide_contrast(const QPointF &point) {
        const auto track = slider_track(6);
        set_contrast(int(std::lround(100 * (point.x() - track.left()) / track.width())));
    }
    void set_update_policy(int value) {
        value = (value + int(update_policies.size())) % int(update_policies.size());
        if (update_policy == value) return;
        update_policy = value; prefs.set_update_profile(value);
        epaper.set_mode(update_policies[update_policy].screen_mode);
        if (repaint.isActive()) { repaint.stop(); schedule(); }
        view.update();
    }
    void tell(const QString &message) { notice = message; toast.start(); view.update(); }
    int footer_height() const { return prefs.bottom_bar() ? footer : 0; }
    void schedule(bool urgent = false) {
        const auto &policy = update_policies[update_policy];
        const int delay = urgent ? policy.interactive_ms : policy.output_ms;
        if (!repaint.isActive() || repaint.remainingTime() > delay) repaint.start(delay);
    }
    void refresh() {
        if (!sessions[active]) return;
        const QRect dirty = sessions[active]->render();
        if (!dirty.isEmpty()) view.update(dirty.translated(margin, margin));
    }
    void layout() {
        for (auto &s : sessions) if (s) s->layout(int(view.width()) - 2 * margin, int(view.height()) - 2 * margin - footer_height() - ime_height());
        epaper.resize(view.size());
        if (overlay == Overlay::Unicode) unicode_clamp(true);
        schedule(); view.update();
    }
    void choose(int index, const std::vector<std::string> &command = {}) {
        usb.close();
        index = (index + TERMINALS) % TERMINALS;
        if (index != active && sessions[active]) sessions[active]->hibernate();
        if (!sessions[index]) {
            auto next = std::make_unique<Session>(&view, pixels, clipboard,
                [this, index](bool urgent) { if (active == index) schedule(urgent); },
                [this, index](Session *session) { QTimer::singleShot(0, &view, [this, index, session] {
                    if (sessions[index].get() != session) return;
                    if (pen_session == index) cancel_pen();
                    sessions[index].reset();
                    if (!count()) { QCoreApplication::quit(); return; }
                    if (active == index) {
                        for (int step = 1; step < TERMINALS; ++step) {
                            const int next = (index + step) % TERMINALS;
                            if (sessions[next]) { choose(next); break; }
                        }
                    }
                    view.update();
                }); },
                [this](const QString &message) { error = message; overlay = Overlay::Error; view.update(); });
            next->layout(int(view.width()) - 2 * margin, int(view.height()) - 2 * margin - footer_height() - ime_height());
            next->ime.set_method(prefs.input_method());
            next->text_darkness(darkness);
            next->minimum_contrast(contrast);
            next->start(index + 1, count() + 1, demo, command.empty() ? shell : command, prefs.caps_control());
            sessions[index] = std::move(next);
        }
        cancel_pointer();
        active = index; sessions[active]->resume(); overlay = Overlay::None;
        show_terminal = true; toast.start(); refresh(); view.update();
    }
    void unicode_keyboard() {
        cancel_pointer();
        if (overlay == Overlay::Unicode) overlay = unicode_return;
        else {
            unicode_return = overlay == Overlay::Usb && usb.typewriter() ? Overlay::Usb : Overlay::None;
            overlay = Overlay::Unicode;
            unicode_hex.clear();
            unicode_clamp(true);
        }
        view.update();
    }
    void shortcut_result(ShortcutSettings::Result result) {
        if (result == ShortcutSettings::Back) settings_page(SettingsNavigation::Main);
        if (result == ShortcutSettings::Done) overlay = Overlay::None;
        if (result == ShortcutSettings::Next) usb_page();
        if (result == ShortcutSettings::Wifi) wifi_page();
        view.update();
    }
    void shortcut_page() { cancel_pointer(); usb.close(); wifi.close(); shortcuts.open(); overlay = Overlay::Shortcuts; view.update(); }
    void usb_page() { cancel_pointer(); wifi.close(); usb.open(); overlay = Overlay::Usb; view.update(); }
    void wifi_page() { cancel_pointer(); usb.close(); wifi.open(); overlay = Overlay::Wifi; view.update(); }
    void licenses_page() { cancel_pointer(); licenses.open(); overlay = Overlay::Licenses; view.update(); }
    void settings_page(int item) {
        cancel_pointer();
        if (item == SettingsNavigation::Shortcuts) shortcut_page();
        else if (item == SettingsNavigation::Usb) usb_page();
        else if (item == SettingsNavigation::Wifi) wifi_page();
        else { usb.close(); wifi.close(); overlay = item == SettingsNavigation::Done ? Overlay::None : Overlay::Settings; selected = 12; }
        view.update();
    }
    void licenses_result(LegalNotices::Result result) {
        if (result != LegalNotices::Stay) settings_page(int(result) - 1);
        view.update();
    }
    void usb_result(UsbTools::Result result) {
        if (result == UsbTools::Main) settings_page(SettingsNavigation::Main);
        else if (result == UsbTools::Back) shortcut_page();
        else if (result == UsbTools::Done) overlay = Overlay::None;
        else if (result == UsbTools::Methods) { methods_return = Overlay::Usb; overlay = Overlay::Methods; selected = prefs.input_method(); }
        else if (result == UsbTools::Unicode) unicode_keyboard();
        else if (result == UsbTools::Next) wifi_page();
        view.update();
    }
    void wifi_result(WifiSettings::Result result) {
        if (result == WifiSettings::Main) settings_page(SettingsNavigation::Main);
        else if (result == WifiSettings::Shortcuts) shortcut_page();
        else if (result == WifiSettings::Back) usb_page();
        else if (result == WifiSettings::Done) overlay = Overlay::None;
        view.update();
    }
    void settings() { cancel_pointer(); usb.close(); wifi.close(); overlay = overlay == Overlay::Settings || overlay == Overlay::Shortcuts || overlay == Overlay::Methods || overlay == Overlay::Usb || overlay == Overlay::Wifi || overlay == Overlay::Licenses ? Overlay::None : Overlay::Settings; selected = 0; view.update(); }
    void quit() { cancel_pointer(); usb.pause(); wifi.close(); overlay = Overlay::Quit; selected = 0; view.update(); }
    void set_bar(bool visible) { prefs.set_bottom_bar(visible); layout(); }
    void toggle_bar() { set_bar(!prefs.bottom_bar()); }
    void set_caps(bool control) { prefs.set_caps_control(control); input.set_caps_control(control); leds.set_locked(input.caps_locked()); view.update(); }
    void set_method(int method) {
        // Validate/load before changing any saved preference.
        InputMethod probe; probe.set_method(method);
        prefs.set_input_method(method);
        for (auto &session : sessions) if (session) session->ime.set_method(method);
        usb.set_method(method);
        overlay = methods_return; selected = 3; layout();
    }
    int unicode_tab_columns() const {
        return std::clamp(int((panel().width() - 44) / 132), 3, int(UnicodeKeyboard::CategoryCount));
    }
    int unicode_tab_rows() const {
        return (UnicodeKeyboard::CategoryCount + unicode_tab_columns() - 1) / unicode_tab_columns();
    }
    QRectF unicode_tab(int index) const {
        const auto p = panel();
        const int columns = unicode_tab_columns();
        const qreal gap = 6;
        const qreal width = (p.width() - 44 - (columns - 1) * gap) / columns;
        return {p.left() + 22 + (index % columns) * (width + gap),
                p.top() + 96 + (index / columns) * 48, width, 42};
    }
    QRectF unicode_grid() const {
        const auto p = panel();
        const qreal top = p.top() + 96 + unicode_tab_rows() * 48 + 8;
        return {p.left() + 22, top, p.width() - 44, std::max<qreal>(78, p.bottom() - 84 - top)};
    }
    int unicode_columns() const { return std::max(4, int(unicode_grid().width() / 82)); }
    int unicode_visible_rows() const { return std::max(1, int(unicode_grid().height() / 76)); }
    qreal unicode_cell_height() const { return unicode_grid().height() / unicode_visible_rows(); }
    QRectF unicode_cell(int visible_index) const {
        const auto grid = unicode_grid();
        const int columns = unicode_columns();
        const qreal width = grid.width() / columns;
        const qreal height = unicode_cell_height();
        return {grid.left() + (visible_index % columns) * width,
                grid.top() + (visible_index / columns) * height, width, height};
    }
    QRectF unicode_settings_button() const {
        const auto p = panel(); return {p.left() + 22, p.bottom() - 66, 170, 46};
    }
    QRectF unicode_done_button() const {
        const auto p = panel(); return {p.right() - 152, p.bottom() - 66, 130, 46};
    }
    int unicode_max_first_row() const {
        const int count = int(UnicodeKeyboard::characters(unicode_category).size());
        const int rows = (count + unicode_columns() - 1) / unicode_columns();
        return std::max(0, rows - unicode_visible_rows());
    }
    void unicode_clamp(bool reveal) {
        const int count = int(UnicodeKeyboard::characters(unicode_category).size());
        unicode_selected = std::clamp(unicode_selected, 0, std::max(0, count - 1));
        unicode_first_row = std::clamp(unicode_first_row, 0, unicode_max_first_row());
        if (!reveal || !count) return;
        const int row = unicode_selected / unicode_columns();
        if (row < unicode_first_row) unicode_first_row = row;
        if (row >= unicode_first_row + unicode_visible_rows()) unicode_first_row = row - unicode_visible_rows() + 1;
    }
    void unicode_set_category(int category) {
        unicode_category = (category + UnicodeKeyboard::CategoryCount) % UnicodeKeyboard::CategoryCount;
        unicode_selected = unicode_first_row = 0;
        unicode_hex.clear();
        unicode_clamp(true); view.update();
    }
    void unicode_scroll(int rows) {
        unicode_first_row = std::clamp(unicode_first_row + rows, 0, unicode_max_first_row());
        view.update();
    }
    void unicode_move(int cells) {
        const int count = int(UnicodeKeyboard::characters(unicode_category).size());
        if (!count) return;
        unicode_selected = std::clamp(unicode_selected + cells, 0, count - 1);
        unicode_hex.clear(); unicode_clamp(true); view.update();
    }
    void unicode_commit(char32_t codepoint) {
        if (!sessions[active]) return;
        const auto bytes = UnicodeKeyboard::utf8(codepoint);
        if (bytes.isEmpty()) return;
        if (unicode_return == Overlay::Usb) { usb.insert(QString::fromUtf8(bytes)); unicode_hex.clear(); view.update(); return; }
        sessions[active]->ime.reset();
        sessions[active]->text_input(bytes); unicode_hex.clear(); schedule(true); view.update();
    }
    void unicode_commit_selected() {
        const auto &characters = UnicodeKeyboard::characters(unicode_category);
        if (unicode_selected >= 0 && unicode_selected < int(characters.size())) unicode_commit(characters[size_t(unicode_selected)]);
    }
    void unicode_hex_commit() {
        bool ok = false;
        const auto codepoint = char32_t(unicode_hex.toUInt(&ok, 16));
        if (!ok || !UnicodeKeyboard::selectable(codepoint)) return;
        const int category = UnicodeKeyboard::category_for(codepoint);
        unicode_category = category;
        unicode_selected = UnicodeKeyboard::index_of(category, codepoint);
        unicode_clamp(true);
        unicode_commit(codepoint);
    }
    void unicode_key(const MappedInput &event) {
        if (event.type != QEvent::KeyPress) return;
        const int key = event.key;
        if (key == Qt::Key_F2) { settings(); return; }
        if (key == Qt::Key_Escape) { if (unicode_return == Overlay::Usb) usb.pause(); overlay = unicode_return; unicode_hex.clear(); view.update(); return; }
        if (key == Qt::Key_Backspace && !unicode_hex.isEmpty()) { unicode_hex.chop(1); view.update(); return; }
        if (!(event.modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            const QString candidate = !event.text.isEmpty() ? event.text.left(1) :
                (key >= Qt::Key_0 && key <= Qt::Key_9 ? QString(QChar(ushort(key))) : QString());
            if (candidate.size() == 1 && QString("0123456789abcdefABCDEF").contains(candidate) && unicode_hex.size() < 6) {
                unicode_hex += candidate.toUpper(); view.update(); return;
            }
        }
        if (key == Qt::Key_Tab) { unicode_set_category(unicode_category + 1); return; }
        if (key == Qt::Key_Backtab) { unicode_set_category(unicode_category - 1); return; }
        if (key == Qt::Key_Left) { unicode_move(-1); return; }
        if (key == Qt::Key_Right) { unicode_move(1); return; }
        if (key == Qt::Key_Up) { unicode_move(-unicode_columns()); return; }
        if (key == Qt::Key_Down) { unicode_move(unicode_columns()); return; }
        if (key == Qt::Key_PageUp) { unicode_move(-unicode_columns() * unicode_visible_rows()); return; }
        if (key == Qt::Key_PageDown) { unicode_move(unicode_columns() * unicode_visible_rows()); return; }
        if (key == Qt::Key_Home) { unicode_selected = unicode_first_row = 0; unicode_hex.clear(); view.update(); return; }
        if (key == Qt::Key_End) {
            unicode_selected = std::max(0, int(UnicodeKeyboard::characters(unicode_category).size()) - 1);
            unicode_hex.clear(); unicode_clamp(true); view.update(); return;
        }
        if ((key == Qt::Key_Return || key == Qt::Key_Enter) && !event.repeat) {
            if (unicode_hex.isEmpty()) unicode_commit_selected(); else unicode_hex_commit();
            return;
        }
        if (key == Qt::Key_Space && !event.repeat && unicode_hex.isEmpty()) unicode_commit_selected();
    }
    void activate() {
        if (overlay == Overlay::Settings) {
            if (selected == 0) set_caps(!prefs.caps_control());
            else if (selected == 1) toggle_bar();
            else if (selected == 3) { methods_return = Overlay::Settings; overlay = Overlay::Methods; selected = prefs.input_method(); }
            else if (selected == 4) set_update_policy(update_policy + 1);
            else if (selected == 7) overlay = Overlay::None;
            else if (selected == 8) shortcut_page();
            else if (selected == 9) usb_page();
            else if (selected == 10) licenses_page();
            else if (selected == 11) wifi_page();
            else if (selected == 12) settings_page(SettingsNavigation::Main);
        } else if (overlay == Overlay::Methods) {
            if (selected < InputMethod::COUNT) set_method(selected);
            else settings_page(selected - InputMethod::COUNT);
        } else if (overlay == Overlay::Quit) {
            if (selected == 1) QCoreApplication::quit();
            else overlay = Overlay::None;
        } else overlay = Overlay::None;
        view.update();
    }
    void dialog_key(const MappedInput &event) {
        if (overlay == Overlay::Licenses) { licenses_result(licenses.key(event)); return; }
        if (overlay == Overlay::Usb) { usb_result(usb.key(event)); return; }
        if (overlay == Overlay::Wifi) { wifi_result(wifi.key(event)); return; }
        if (event.type != QEvent::KeyPress) return;
        if (overlay == Overlay::Unicode) { unicode_key(event); return; }
        if (overlay == Overlay::Shortcuts) { shortcut_result(shortcuts.key(event)); return; }
        const int key = event.key;
        if (overlay == Overlay::Settings && key == Qt::Key_PageDown) { shortcut_page(); return; }
        if (key == Qt::Key_Escape) { overlay = overlay == Overlay::Methods ? methods_return : Overlay::None; selected = 0; view.update(); return; }
        if (overlay == Overlay::Quit && key == Qt::Key_N) { overlay = Overlay::None; view.update(); return; }
        if (overlay == Overlay::Quit && key == Qt::Key_Y) { selected = 1; activate(); return; }
        if (overlay == Overlay::Settings && selected < 7 && (key == Qt::Key_Left || key == Qt::Key_Right)) {
            if (selected == 0) set_caps(key == Qt::Key_Left);
            else if (selected == 1) set_bar(key == Qt::Key_Left);
            else if (selected == 2) zoom(pixels + (key == Qt::Key_Left ? -2 : 2));
            else if (selected == 4) set_update_policy(update_policy + (key == Qt::Key_Left ? -1 : 1));
            else if (selected == 5) set_darkness(darkness + (key == Qt::Key_Left ? -5 : 5));
            else if (selected == 6) set_contrast(contrast + (key == Qt::Key_Left ? -5 : 5));
            return;
        }
        if (overlay == Overlay::Settings && (selected == 5 || selected == 6) &&
            (key == Qt::Key_Home || key == Qt::Key_End)) {
            if (selected == 5) set_darkness(key == Qt::Key_Home ? 0 : 100);
            else set_contrast(key == Qt::Key_Home ? 0 : 100);
            return;
        }
        if (overlay == Overlay::Settings && (key == Qt::Key_Tab || key == Qt::Key_Backtab || key == Qt::Key_Up || key == Qt::Key_Down)) {
            const int order[] = {0, 1, 2, 3, 4, 5, 6, 10, 12, 8, 9, 11, 7};
            int position = 0; while (position < 12 && order[position] != selected) ++position;
            const bool back = key == Qt::Key_Backtab || key == Qt::Key_Up || (event.modifiers & Qt::ShiftModifier);
            selected = order[(position + (back ? 12 : 1)) % 13]; view.update(); return;
        }
        const int choices = overlay == Overlay::Settings ? 13 : overlay == Overlay::Methods ? InputMethod::COUNT + SettingsNavigation::Count : overlay == Overlay::Quit ? 2 : 1;
        if (key == Qt::Key_Tab || key == Qt::Key_Down || key == Qt::Key_Right) selected = (selected + 1) % choices;
        else if (key == Qt::Key_Backtab || key == Qt::Key_Up || key == Qt::Key_Left) selected = (selected + choices - 1) % choices;
        else if ((key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Space) && !event.repeat) activate();
        view.update();
    }
    void key(const QKeyEvent &event) {
        const auto mapped = input.map(event, overlay == Overlay::None ? active : -1);
        if (overlay == Overlay::Usb && (mapped.action == InputAction::Copy || mapped.action == InputAction::Cut || mapped.action == InputAction::Paste)) {
            usb.clipboard(mapped.action); view.update(); return;
        }
        if (event.key() == Qt::Key_CapsLock || event.nativeScanCode() == 66) leds.set_locked(input.caps_locked());
        if (overlay == Overlay::Shortcuts && (mapped.action == InputAction::Copy || mapped.action == InputAction::Cut || mapped.action == InputAction::Paste)) {
            shortcuts.clipboard(mapped.action); view.update(); return;
        }
        switch (mapped.action) {
        case InputAction::Copy:
            if (sessions[active] && overlay == Overlay::None) tell(sessions[active]->copy() ? "Copied" : "Drag across text to select it first");
            break;
        case InputAction::Paste:
            if (sessions[active] && overlay == Overlay::None) { sessions[active]->paste(); schedule(true); view.update(); }
            break;
        case InputAction::Cut:
            if (sessions[active] && overlay == Overlay::None) {
                const bool copied = sessions[active]->copy();
                error = copied ? "Copied the selection. Terminal output is read-only; use the running editor's Cut command to delete text. OSC 52 shares the clipboard, but cannot delete an editor's text."
                               : "Use the running editor's Cut command. OSC 52 can copy its selection into Inkline's clipboard.";
                overlay = Overlay::Error; view.update();
            }
            break;
        case InputAction::Settings: settings(); break;
        case InputAction::UnicodeKeyboard: unicode_keyboard(); break;
        case InputAction::Quit: quit(); break;
        case InputAction::Previous: choose(active + TERMINALS - 1); break;
        case InputAction::Next: choose(active + 1); break;
        case InputAction::SelectTerminal: choose(mapped.target_terminal); break;
        case InputAction::HistoryUp: if (sessions[active] && overlay == Overlay::None) sessions[active]->scroll(-1); break;
        case InputAction::HistoryDown: if (sessions[active] && overlay == Overlay::None) sessions[active]->scroll(1); break;
        case InputAction::Send:
            if (mapped.terminal < 0) dialog_key(mapped);
            else if (sessions[mapped.terminal]) { sessions[mapped.terminal]->key(mapped); if (mapped.terminal == active) { schedule(true); if (ime_height()) view.update(); } }
            break;
        case InputAction::Ignore: break;
        }
    }
    QRectF panel() const {
        if (overlay == Overlay::Unicode || (overlay == Overlay::Usb && usb.typewriter())) return view.boundingRect().adjusted(12, 12, -12, -12);
        if (overlay == Overlay::Settings || overlay == Overlay::Shortcuts || overlay == Overlay::Usb || overlay == Overlay::Wifi || overlay == Overlay::Licenses) {
            const qreal w = std::min<qreal>(1040, view.width() - 48), h = std::min<qreal>(1060, view.height() - 48);
            return {(view.width() - w) / 2, (view.height() - h) / 2, w, h};
        }
        const qreal w = std::min<qreal>(840, view.width() - 48);
        const qreal h = std::min<qreal>((overlay == Overlay::Settings || overlay == Overlay::Shortcuts || overlay == Overlay::Usb || overlay == Overlay::Wifi || overlay == Overlay::Licenses) ? 940 : overlay == Overlay::Methods ? 650 : 360, view.height() - 48);
        return {(view.width() - w) / 2, (view.height() - h) / 2, w, h};
    }
    qreal row_step() const { return std::clamp((panel().height() - 150) / 7, qreal(68), qreal(92)); }
    QRectF row(int index) const { const auto p = panel(); const auto step = row_step(); return {p.x() + 22, p.y() + 74 + index * step, p.width() - 44, step - 2}; }
    QRectF slider_track(int index) const { const auto r = row(index); return {r.left() + 100, r.y() + r.height() - 25, r.width() - 200, 4}; }
    QRectF choice(int group, int index) const { const auto r = row(group); const qreal w = (r.width() - 18) / 2; return {r.x() + index * (w + 18), r.y() + 28, w, r.height() - 32}; }
    QRectF method_row(int index) const { const auto p = panel(); return {p.x() + 22, p.y() + 78 + index * 64, p.width() - 44, 54}; }
    QRectF font_button(int index) const { const auto r = row(2); return {index ? r.right() - 90 : r.left(), r.y() + 28, 90, r.height() - 32}; }
    QRectF update_choice(int index) const {
        const auto r = row(4); const qreal gap = 8;
        const qreal w = (r.width() - (update_policies.size() - 1) * gap) / update_policies.size();
        return {r.x() + index * (w + gap), r.y() + 28, w, r.height() - 32};
    }
    QRectF close_button() const { const auto p = panel(); return {p.right() - 160, p.bottom() - 70, 138, 48}; }
    QRectF confirm_button(int index) const {
        const auto p = panel(); const qreal w = (p.width() - 66) / 2;
        return {p.x() + 22 + index * (w + 22), p.bottom() - 78, w, 54};
    }
    void focus(QPainter &p, const QRectF &box) {
        p.save(); p.setPen(QPen(Qt::black, 2, Qt::DashLine)); p.setBrush(Qt::NoBrush); p.drawRect(box.adjusted(-5, -5, 5, 5)); p.restore();
    }
    void button(QPainter &p, const QRectF &box, const QString &text, bool focused, bool chosen = false) {
        p.fillRect(box, chosen ? Qt::black : Qt::white); p.setPen(Qt::black); p.drawRect(box);
        p.setPen(chosen ? Qt::white : Qt::black); font(p, 26, chosen);
        p.drawText(box.adjusted(12, 0, -12, 0), Qt::AlignCenter, text); p.setPen(Qt::black);
        if (focused) focus(p, box);
    }
    QRectF ime_area() const { return {0, view.height() - footer_height() - ime_height(), view.width(), qreal(ime_height())}; }
    QRectF candidate_box(int index) const { const auto area = ime_area(); const qreal w = area.width() / 9; return {index * w, area.y() + 48, w, 54}; }
    void paint_ime(QPainter &p) {
        if (!ime_height() || !sessions[active]) return;
        const auto &ime = sessions[active]->ime;
        const auto area = ime_area(); p.fillRect(area, Qt::white); p.setPen(Qt::black); p.drawLine(area.topLeft(), area.topRight());
        font(p, 24, true);
        p.drawText(area.adjusted(12, 3, -12, -area.height() + 42), Qt::AlignLeft | Qt::AlignVCenter,
            QString("%1  %2").arg(InputMethod::name(ime.method()), ime.preedit()));
        font(p, 17);
        p.drawText(area.adjusted(12, 3, -12, -area.height() + 42), Qt::AlignRight | Qt::AlignVCenter,
                   ime.pending() ? QString("Space / Enter: choose    [ ]: page %1    Esc: cancel").arg(ime.page() + 1) : "Settings: input method");
        const auto candidates = ime.candidates();
        font(p, 23);
        for (int i = 0; i < candidates.size(); ++i) {
            const auto box = candidate_box(i); p.drawRect(box);
            const auto label = QString("%1 %2").arg(i + 1).arg(candidates[i]);
            p.drawText(box.adjusted(4, 0, -4, 0), Qt::AlignCenter, QFontMetrics(p.font()).elidedText(label, Qt::ElideRight, int(box.width()) - 8));
        }
    }
    void paint(QPainter &p) {
        p.fillRect(view.boundingRect(), Qt::white);
        if (sleep_indicator) {
            const auto bounds = view.boundingRect();
            const qreal shortest = std::min(bounds.width(), bounds.height());
            const qreal icon_size = std::clamp(shortest * 0.20, qreal(120), qreal(240));
            const QPointF center(bounds.center().x(), bounds.center().y() - icon_size * 0.55);
            const QRectF icon(center.x() - icon_size / 2, center.y() - icon_size / 2,
                              icon_size, icon_size);
            p.setRenderHint(QPainter::Antialiasing, true);
            p.setPen(QPen(Qt::black, std::max<qreal>(8, icon_size * 0.075),
                          Qt::SolidLine, Qt::RoundCap));
            p.setBrush(Qt::NoBrush);
            p.drawArc(icon, 35 * 16, 290 * 16);
            p.drawLine(QPointF(center.x(), icon.top() - icon_size * 0.05),
                       QPointF(center.x(), center.y() + icon_size * 0.08));
            p.setRenderHint(QPainter::Antialiasing, false);
            p.setPen(Qt::black);
            font(p, std::clamp(int(shortest * 0.070), 46, 82), true);
            const QRectF title(24, center.y() + icon_size * 0.72,
                               bounds.width() - 48, 100);
            p.drawText(title, Qt::AlignHCenter | Qt::AlignTop, "INKLINE IS ASLEEP");
            font(p, std::clamp(int(shortest * 0.030), 24, 36));
            const QRectF help(24, title.bottom() + 18, bounds.width() - 48, 60);
            p.drawText(help, Qt::AlignHCenter | Qt::AlignTop,
                       "Press the power button to wake");
            return;
        }
        if (sessions[active]) {
            const auto &image = sessions[active]->frame();
            const QRectF terminal(margin, margin, image.width(), image.height());
            const QRectF exposed = p.hasClipping() ? terminal.intersected(p.clipBoundingRect()) : terminal;
            if (!exposed.isEmpty())
                p.drawImage(exposed, image, exposed.translated(-margin, -margin));
        }
        paint_ime(p);
        if (prefs.bottom_bar()) {
            const auto top = view.height() - footer;
            p.setPen(Qt::black); p.drawLine(QPointF(0, top), QPointF(view.width(), top));
            const QString labels[] = {"Esc", battery.compact(), "Quit", "Settings"};
            font(p, 23);
            for (int i = 0; i < 4; ++i) {
                QRectF box(view.width() * i / 4, top, view.width() / 4, footer);
                if (i) p.drawLine(box.topLeft(), box.bottomLeft());
                font(p, 23);
                if (i == 1) {
                    p.drawText(box.adjusted(0, 2, 0, -20), Qt::AlignCenter, labels[i]);
                    font(p, 14); p.drawText(box.adjusted(0, 34, 0, 0), Qt::AlignCenter, modem.compact());
                }
                else if (i < 3) p.drawText(box, Qt::AlignCenter, labels[i]);
                else {
                    p.drawText(box.adjusted(0, 2, 0, -20), Qt::AlignCenter, labels[i]);
                    font(p, 14); p.drawText(box.adjusted(0, 34, 0, 0), Qt::AlignCenter, terminal_label());
                }
            }
        }
        if (show_terminal && !prefs.bottom_bar() && overlay == Overlay::None) {
            const QRectF box(view.width() - 190, 12, 178, 40);
            p.fillRect(box, Qt::white); p.setPen(Qt::black); p.drawRect(box); font(p, 20);
            p.drawText(box, Qt::AlignCenter, terminal_label());
        }
        if (!notice.isEmpty() && overlay == Overlay::None) {
            font(p, 24); const auto w = std::min<qreal>(view.width() - 24, QFontMetrics(p.font()).horizontalAdvance(notice) + 36);
            const QRectF box((view.width() - w) / 2, 14, w, 48); p.fillRect(box, Qt::white); p.drawRect(box); p.drawText(box, Qt::AlignCenter, notice);
        }
        if (overlay == Overlay::None) return;
        if (overlay == Overlay::Shortcuts) { shortcuts.paint(p, panel()); return; }
        if (overlay == Overlay::Usb) { usb.paint(p, panel()); return; }
        if (overlay == Overlay::Wifi) { wifi.paint(p, panel()); return; }
        if (overlay == Overlay::Licenses) { licenses.paint(p, panel()); return; }
        // Keep the terminal around Settings visible as a live text preview.
        if (overlay != Overlay::Settings) p.fillRect(view.boundingRect(), QColor(255, 255, 255, 205));
        const auto box = panel(); p.fillRect(box, Qt::white); p.setPen(QPen(Qt::black, 2)); p.drawRect(box);
        font(p, 30, true);
        p.drawText(box.adjusted(22, 20, -22, -box.height() + 65), Qt::AlignLeft | Qt::AlignVCenter,
                   overlay == Overlay::Unicode ? "Unicode keyboard" : overlay == Overlay::Settings ? "Inkline settings" : overlay == Overlay::Methods ? "Input method" : overlay == Overlay::Quit ? "Quit Inkline?" : "Inkline");
        if (overlay == Overlay::Unicode) {
            font(p, 16);
            p.drawText(box.adjusted(22, 65, -22, -box.height() + 90), Qt::AlignLeft | Qt::AlignVCenter,
                       "Tap to type · drag to scroll · Tab changes category · hex + Enter · F2 settings · Esc closes");
            for (int i = 0; i < UnicodeKeyboard::CategoryCount; ++i) {
                const auto tab = unicode_tab(i);
                p.fillRect(tab, i == unicode_category ? Qt::black : Qt::white);
                p.setPen(i == unicode_category ? Qt::white : Qt::black); p.drawRect(tab);
                font(p, 18, i == unicode_category);
                p.drawText(tab.adjusted(4, 0, -4, 0), Qt::AlignCenter,
                           QFontMetrics(p.font()).elidedText(UnicodeKeyboard::category_name(i), Qt::ElideRight, int(tab.width()) - 8));
            }
            const auto &characters = UnicodeKeyboard::characters(unicode_category);
            const int columns = unicode_columns();
            const int first = unicode_first_row * columns;
            const int visible = columns * unicode_visible_rows();
            p.save(); p.setClipRect(unicode_grid());
            for (int slot = 0; slot < visible && first + slot < int(characters.size()); ++slot) {
                const int index = first + slot;
                const auto cell = unicode_cell(slot);
                p.setPen(QPen(Qt::black, index == unicode_selected ? 3 : 1)); p.drawRect(cell);
                QFont character_font; character_font.setFamilies({"Noto Sans Mono CJK SC", "Noto Sans", "Noto Mono", "Noto Sans Symbols 2", "Unifont", "Unifont Upper"});
                character_font.setPixelSize(std::clamp(int(cell.height() * 0.45), 22, 38)); p.setFont(character_font);
                p.drawText(cell.adjusted(3, 2, -3, -20), Qt::AlignCenter, UnicodeKeyboard::preview(characters[size_t(index)]));
                font(p, 11); p.drawText(cell.adjusted(2, cell.height() - 23, -2, -2), Qt::AlignCenter,
                                         UnicodeKeyboard::code_label(characters[size_t(index)]));
            }
            p.restore(); p.setPen(Qt::black); p.drawRect(unicode_grid());
            button(p, unicode_settings_button(), "Settings", false);
            button(p, unicode_done_button(), "Done", false);
            font(p, 17);
            QString detail = QString("%1 characters · row %2/%3")
                .arg(characters.size()).arg(unicode_first_row + 1).arg(unicode_max_first_row() + 1);
            if (!unicode_hex.isEmpty()) {
                bool ok = false; const auto codepoint = char32_t(unicode_hex.toUInt(&ok, 16));
                detail = QString("U+%1 · %2").arg(unicode_hex, ok && UnicodeKeyboard::selectable(codepoint) ? "Enter inserts" : "not selectable text");
            } else if (!characters.empty()) detail += " · " + UnicodeKeyboard::code_label(characters[size_t(unicode_selected)]);
            p.drawText(QRectF(unicode_settings_button().right() + 14, unicode_settings_button().top(),
                              unicode_done_button().left() - unicode_settings_button().right() - 28, unicode_settings_button().height()),
                       Qt::AlignCenter, detail);
        } else if (overlay == Overlay::Settings) {
            button(p, licenses_button(), "About & licenses", selected == 10);
            const QString labels[] = {"Caps Lock key", "Bottom bar", "Text size", "Input method", "E-paper updates", "Text darkness", "Minimum contrast"};
            for (int i = 0; i < 7; ++i) {
                const auto r = row(i); font(p, 22); p.drawText(r.adjusted(0, 0, 0, -r.height() + 28), Qt::AlignLeft | Qt::AlignVCenter, labels[i]);
                if (selected == i) focus(p, r);
            }
            button(p, choice(0, 0), prefs.caps_control() ? "●  Control" : "○  Control", false, prefs.caps_control());
            button(p, choice(0, 1), !prefs.caps_control() ? "●  Caps Lock" : "○  Caps Lock", false, !prefs.caps_control());
            button(p, choice(1, 0), prefs.bottom_bar() ? "●  Shown" : "○  Shown", false, prefs.bottom_bar());
            button(p, choice(1, 1), !prefs.bottom_bar() ? "●  Hidden" : "○  Hidden", false, !prefs.bottom_bar());
            button(p, font_button(0), "−", false); button(p, font_button(1), "+", false);
            font(p, 28, true); p.drawText(row(2).adjusted(110, 32, -110, -4), Qt::AlignCenter, QString("%1 px").arg(pixels));
            const auto r = row(3); button(p, r.adjusted(0, 32, 0, -4), InputMethod::name(prefs.input_method()) + "  ›", false);
            for (int i = 0; i < int(update_policies.size()); ++i)
                button(p, update_choice(i), update_policies[i].name, false, update_policy == i);
            font(p, 16);
            p.drawText(row(4).adjusted(190, 0, 0, -row(4).height() + 27), Qt::AlignRight | Qt::AlignVCenter,
                       QString::fromUtf8(update_policies[update_policy].detail));
            for (int index : {5, 6}) {
                const int value = index == 5 ? darkness : contrast;
                const auto track = slider_track(index); p.fillRect(track, Qt::black);
                const QPointF knob(track.left() + value * track.width() / 100, track.center().y());
                p.setBrush(Qt::white); p.drawEllipse(knob, 13, 13); p.setBrush(Qt::NoBrush);
                font(p, 18);
                const auto r = row(index);
                p.drawText(r.adjusted(0, 28, -r.width() + 90, -2), Qt::AlignVCenter, index == 5 ? "Lighter" : "Off");
                p.drawText(r.adjusted(r.width() - 90, 28, 0, -2), Qt::AlignVCenter | Qt::AlignRight, index == 5 ? "Darker" : "Strong");
                p.drawText(r.adjusted(220, 0, 0, -r.height() + 26), Qt::AlignRight | Qt::AlignVCenter,
                           index == 5 ? QString("%1%  ·  50% = normal").arg(value)
                                      : QString("%1% luminance gap  ·  0% = off").arg(value));
            }
            const auto help_top = row(6).bottom() + 8;
            if (close_button().top() - help_top >= 24) {
                font(p, 18);
                p.drawText(QRectF(box.left() + 22, help_top, box.width() - 44, close_button().top() - help_top - 5),
                           Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                           "Solid fill = active. Dashed outline = keyboard focus.  Tab / ↑↓: focus; ←→: change.\nDisplay tuning stays in RAM; changing it never writes the tablet storage.");
            }
            const int nav = selected == 12 ? 0 : selected == 8 ? 1 : selected == 9 ? 2 : selected == 11 ? 3 : selected == 7 ? 4 : -1;
            SettingsNavigation::paint(p, box, SettingsNavigation::Main, nav);
        } else if (overlay == Overlay::Methods) {
            const QString names[] = {"Off — direct keyboard", "Romaji — Japanese hiragana", "US-International — accented letters", "Pinyin — Chinese", "Zhuyin — Chinese (basic layout)", "Wubi 86 — Chinese"};
            for (int i = 0; i < InputMethod::COUNT; ++i)
                button(p, method_row(i), (prefs.input_method() == i ? "●  " : "○  ") + names[i], selected == i, prefs.input_method() == i);
            font(p, 19); p.drawText(box.adjusted(22, 480, -22, -84), Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap,
                "Type to compose. Space / Enter picks the first candidate.\n1–9 or a tap picks a candidate; [ / ] changes pages.\nBackspace edits composition; Escape cancels it.");
            SettingsNavigation::paint(p, box, methods_return == Overlay::Usb ? SettingsNavigation::Usb : SettingsNavigation::Main, selected - InputMethod::COUNT);
        } else if (overlay == Overlay::Quit) {
            font(p, 23);
            const auto message = QString("This ends all %1 open terminal%2 and returns to your notebooks.").arg(count()).arg(count() == 1 ? "" : "s");
            p.drawText(box.adjusted(22, 90, -22, -105), Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, message);
            button(p, confirm_button(0), "Cancel", selected == 0); button(p, confirm_button(1), "Quit", selected == 1);
        } else {
            font(p, 23); p.drawText(box.adjusted(22, 85, -22, -80), Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, error);
            button(p, close_button(), "Close", true);
        }
    }
    QRectF licenses_button() const { const auto p = panel(); return {p.right() - 254, p.top() + 20, 232, 44}; }
    void click(const QPointF &point) {
        if (overlay == Overlay::Licenses) { licenses_result(licenses.click(point)); return; }
        if (overlay == Overlay::Shortcuts) { shortcut_result(shortcuts.click(point)); return; }
        if (overlay == Overlay::Usb) { usb_result(usb.click(point)); return; }
        if (overlay == Overlay::Wifi) { wifi_result(wifi.click(point)); return; }
        if (overlay == Overlay::Unicode) {
            for (int i = 0; i < UnicodeKeyboard::CategoryCount; ++i)
                if (unicode_tab(i).contains(point)) { unicode_set_category(i); return; }
            if (unicode_settings_button().contains(point)) { settings(); return; }
            if (unicode_done_button().contains(point)) { overlay = unicode_return; view.update(); return; }
            if (unicode_grid().contains(point)) {
                const auto grid = unicode_grid();
                const int column = std::clamp(int((point.x() - grid.left()) / (grid.width() / unicode_columns())), 0, unicode_columns() - 1);
                const int row = std::clamp(int((point.y() - grid.top()) / unicode_cell_height()), 0, unicode_visible_rows() - 1);
                const int index = (unicode_first_row + row) * unicode_columns() + column;
                const auto &characters = UnicodeKeyboard::characters(unicode_category);
                if (index < int(characters.size())) { unicode_selected = index; unicode_commit_selected(); }
            }
        } else if (overlay == Overlay::Settings) {
            const int navigation = SettingsNavigation::hit(panel(), point);
            if (navigation >= 0) { settings_page(navigation); return; }
            if (licenses_button().contains(point)) { licenses_page(); return; }
            for (int i = 0; i < 2; ++i) {
                if (choice(0, i).contains(point)) { selected = 0; set_caps(i == 0); }
                if (choice(1, i).contains(point)) { selected = 1; set_bar(i == 0); }
                if (font_button(i).contains(point)) { selected = 2; zoom(pixels + (i ? 2 : -2)); }
            }
            for (int i = 0; i < int(update_policies.size()); ++i)
                if (update_choice(i).contains(point)) { selected = 4; set_update_policy(i); }
            if (row(3).contains(point)) { selected = 3; activate(); }

        } else if (overlay == Overlay::Methods) {
            for (int i = 0; i < InputMethod::COUNT; ++i) if (method_row(i).contains(point)) { set_method(i); return; }
            const int navigation = SettingsNavigation::hit(panel(), point);
            if (navigation >= 0) settings_page(navigation);
        } else if (overlay == Overlay::Quit) {
            for (int i = 0; i < 2; ++i) if (confirm_button(i).contains(point)) { selected = i; activate(); }
        } else if (overlay == Overlay::Error) {
            if (close_button().contains(point)) { overlay = Overlay::None; view.update(); }
        } else if (prefs.bottom_bar() && point.y() >= view.height() - footer) {
            const int index = std::clamp(int(4 * point.x() / view.width()), 0, 3);
            if (index == 3) settings();
            else if (index == 2) quit();
            else if (index == 0 && sessions[active]) {
                    MappedInput escape; escape.key = Qt::Key_Escape;
                    sessions[active]->key(escape); escape.type = QEvent::KeyRelease; sessions[active]->key(escape); schedule(true); view.update();
            }
        } else if (ime_height() && sessions[active]) {
            for (int i = 0; i < sessions[active]->ime.candidates().size(); ++i)
                if (candidate_box(i).contains(point)) { sessions[active]->text_input(sessions[active]->ime.candidate(i)); view.update(); return; }
        }
    }
    void pointer_press(const QPointF &point) {
        cancel_pointer();
        press_point = last_point = point; pointer_down = true; dragging = false; press_overlay = overlay;
        if (overlay == Overlay::Licenses) licenses.begin_drag(point);
        if (overlay == Overlay::Unicode && unicode_grid().contains(point)) {
            unicode_drag_y = point.y(); unicode_drag_row = unicode_first_row;
        }
        if (overlay == Overlay::Settings && (row(5).contains(point) || row(6).contains(point))) {
            slider_drag = row(5).contains(point) ? 5 : 6; selected = slider_drag;
            press_slider = slider_drag == 5 ? darkness : contrast;
            if (slider_drag == 5) slide_darkness(point); else slide_contrast(point);
        }
        text_drag = overlay == Overlay::None && text_area().contains(point) && bool(sessions[active]);
        if (text_drag) sessions[active]->select(point - QPointF(margin, margin), true);
        usb_drag = overlay == Overlay::Usb && usb.begin_drag(point);
    }
    void pointer_move(const QPointF &point) {
        if (!pointer_down) return;
        last_point = point;
        if (slider_drag >= 0) { if (slider_drag == 5) slide_darkness(point); else slide_contrast(point); return; }
        if (QLineF(press_point, point).length() >= 8) dragging = true;
        if (dragging && press_overlay == Overlay::Licenses) { licenses.drag(point); view.update(); return; }
        if (dragging && press_overlay == Overlay::Unicode && unicode_grid().contains(press_point)) {
            unicode_first_row = std::clamp(unicode_drag_row + int(std::lround((unicode_drag_y - point.y()) / unicode_cell_height())),
                                           0, unicode_max_first_row());
            view.update(); return;
        }
        if (dragging && text_drag && sessions[active]) {
            sessions[active]->select(point - QPointF(margin, margin), false);
            if (!text_area().contains(point)) { if (!autoscroll.isActive()) autoscroll.start(); }
            else autoscroll.stop();
        }
        if (usb_drag) usb.drag(point);
    }
    void pointer_release(const QPointF &point) {
        if (!pointer_down) return;
        pointer_move(point);
        if (slider_drag >= 0) {
            slider_drag = -1; pointer_down = false;
            return;
        }
        const bool tap = !dragging && press_overlay == overlay;
        pointer_down = false; autoscroll.stop();
        if (text_drag && sessions[active]) sessions[active]->selection_end(!dragging);
        if (usb_drag) usb.end_drag(point);
        if (tap && !text_drag && !usb_drag) click(point);
        text_drag = usb_drag = false;
    }
    void cancel_pointer() {
        cancel_pen();
        if (slider_drag >= 0) {
            if (slider_drag == 5) set_darkness(press_slider); else set_contrast(press_slider);
            slider_drag = -1;
        }
        if (pointer_down && text_drag && sessions[active]) sessions[active]->selection_end(true);
        if (pointer_down && usb_drag) usb.cancel_drag();
        pointer_down = dragging = text_drag = usb_drag = false; autoscroll.stop();
    }
    void cancel_pen() {
        const int target = pen_session;
        pen_session = -1; pen_down = false;
        if (target >= 0 && sessions[target]) sessions[target]->mouse(Mouse::Action::Release, pen_position, pen_modifiers);
    }
    void pointing(QEvent::Type type, const QPointF &position, Qt::KeyboardModifiers modifiers) {
        if (type == QEvent::TabletPress || type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick) {
            cancel_pointer();
            if (!(modifiers & Qt::ShiftModifier) && overlay == Overlay::None && sessions[active] && text_area().contains(position) &&
                sessions[active]->mouse(Mouse::Action::Press, position - QPointF(margin, margin), modifiers))
                pen_session = active;
            else pointer_press(position);
            pen_down = true;
        } else if (type == QEvent::TabletMove || type == QEvent::MouseMove) {
            if (pen_session >= 0 && sessions[pen_session])
                sessions[pen_session]->mouse(Mouse::Action::Motion, position - QPointF(margin, margin), modifiers);
            else if (pen_down) pointer_move(position);
            else if (!(modifiers & Qt::ShiftModifier) && overlay == Overlay::None && sessions[active] && text_area().contains(position))
                sessions[active]->mouse(Mouse::Action::Motion, position - QPointF(margin, margin), modifiers);
        } else if (type == QEvent::TabletRelease || type == QEvent::MouseButtonRelease) {
            if (pen_session >= 0 && sessions[pen_session])
                sessions[pen_session]->mouse(Mouse::Action::Release, position - QPointF(margin, margin), modifiers);
            else if (pen_down) pointer_release(position);
            pen_session = -1; pen_down = false;
        }
        pen_position = position - QPointF(margin, margin); pen_modifiers = modifiers;
    }
    void touch(QTouchEvent &event) {
        if (pen_down) return;
        if (event.type() == QEvent::TouchCancel) {
            cancel_pointer();
            if (gesture == Gesture::Pinch) { zoom(pinch_pixels); }
            gesture = Gesture::None; touch_id = -1; return;
        }
        QList<QEventPoint> live;
        for (const auto &point : event.points()) if (point.state() != QEventPoint::State::Released) live.append(point);
        if (live.size() >= 2 && gesture == Gesture::None && overlay != Overlay::Unicode && overlay != Overlay::Licenses) {
            cancel_pointer(); gesture = Gesture::Pending;
            pinch_pixels = pixels; pinch_a = live[0].id(); pinch_b = live[1].id();
            const auto a = view.mapFromScene(live[0].scenePosition()), b = view.mapFromScene(live[1].scenePosition());
            pinch_distance = QLineF(a, b).length();
            gesture_start = gesture_last = (a + b) / 2;
            scroll_remainder = 0;
            can_scroll = (overlay == Overlay::None && sessions[active] && text_area().contains(a) && text_area().contains(b)) ||
                         (overlay == Overlay::Usb && usb.editor_page()) || overlay == Overlay::Wifi;
        }
        if (gesture != Gesture::None) {
            const QEventPoint *a = nullptr, *b = nullptr;
            for (const auto &point : live) { if (point.id() == pinch_a) a = &point; if (point.id() == pinch_b) b = &point; }
            if (a && b) {
                const auto first = view.mapFromScene(a->scenePosition()), second = view.mapFromScene(b->scenePosition());
                const auto center = (first + second) / 2;
                const auto distance = QLineF(first, second).length();
                if (gesture == Gesture::Pending) {
                    const qreal stretch = std::abs(distance - pinch_distance);
                    const qreal travel = std::abs(center.y() - gesture_start.y());
                    const qreal sideways = center.x() - gesture_start.x();
                    // Lock the gesture after deliberate movement. Small changes
                    // in finger spacing during a scroll must not resize text.
                    if (pinch_distance >= 20 && stretch >= std::max(qreal(12), pinch_distance * 0.06) && stretch > 2 * std::max(travel, std::abs(sideways))) {
                        gesture = Gesture::Pinch;
                    } else if (can_scroll && overlay == Overlay::None && std::abs(sideways) >= 60 && std::abs(sideways) > 1.5 * travel) {
                        gesture = Gesture::Swipe;
                        choose(active + (sideways < 0 ? 1 : -1));
                    } else if (can_scroll && travel >= 12 && travel >= std::abs(sideways)) gesture = Gesture::Scroll;
                }
                if (gesture == Gesture::Pinch) {
                    // Half the proportional response, in single-pixel steps.
                    // Square-root scaling treats opening and closing equally.
                    const auto scale = std::sqrt(std::clamp(distance / pinch_distance, qreal(0.0625), qreal(16)));
                    zoom(int(std::lround(pinch_pixels * scale)));
                }
                if (gesture == Gesture::Scroll && overlay == Overlay::Usb) {
                    usb.scroll(-(center.y() - gesture_last.y()));
                    gesture_last = center;
                } else if (gesture == Gesture::Scroll && overlay == Overlay::Wifi) {
                    wifi.scroll(-(center.y() - gesture_last.y()));
                    gesture_last = center;
                } else if (gesture == Gesture::Scroll && sessions[active]) {
                    scroll_remainder -= center.y() - gesture_last.y();
                    const int height = sessions[active]->cell_height();
                    const int lines = int(scroll_remainder / height);
                    if (lines) { sessions[active]->scroll_lines(lines); scroll_remainder -= lines * height; }
                    gesture_last = center;
                }
            }
            if (live.isEmpty() || event.type() == QEvent::TouchEnd) {
                gesture = Gesture::None; touch_id = -1;
            }
            return;
        }
        if (event.type() == QEvent::TouchBegin && live.size() == 1) {
            touch_id = live[0].id(); pointer_press(view.mapFromScene(live[0].scenePosition()));
        }
        for (const auto &point : event.points()) if (point.id() == touch_id) {
            const auto position = view.mapFromScene(point.scenePosition());
            if (point.state() == QEventPoint::State::Released) { pointer_release(position); touch_id = -1; }
            else pointer_move(position);
        }
        if (event.type() == QEvent::TouchEnd) { if (pointer_down) pointer_release(last_point); touch_id = -1; }
    }
    void wheel(QWheelEvent &event) {
        if (overlay == Overlay::Licenses) {
            licenses.scroll(event.pixelDelta().y() ? -event.pixelDelta().y() : -event.angleDelta().y());
            view.update(); return;
        }
        if (overlay == Overlay::Usb && usb.editor_page()) {
            usb.scroll(event.pixelDelta().y() ? -event.pixelDelta().y() : -event.angleDelta().y() / 2.0);
            view.update(); return;
        }
        if (overlay == Overlay::Wifi) {
            wifi.scroll(event.pixelDelta().y() ? -event.pixelDelta().y() : -event.angleDelta().y() / 2.0);
            view.update(); return;
        }
        if (overlay != Overlay::Unicode) return;
        const int pixels = event.pixelDelta().y();
        const int degrees = event.angleDelta().y();
        const int rows = pixels ? -int(std::copysign(std::max(1, std::abs(pixels) / 24), pixels))
                                : degrees ? -degrees / 120 * std::max(1, unicode_visible_rows() / 2) : 0;
        if (rows) unicode_scroll(rows);
    }

};

TerminalView::TerminalView(QQuickItem *parent, int pixels, bool demo, const QString &path, std::vector<std::string> shell)
    : QQuickPaintedItem(parent), d_(std::make_unique<Private>(*this, pixels, demo, path, std::move(shell))) {
    setOpaquePainting(true); setFillColor(Qt::white); setAcceptedMouseButtons(Qt::LeftButton); setFlag(ItemAcceptsInputMethod); setAcceptTouchEvents(true);
}
TerminalView::~TerminalView() = default;
void TerminalView::start() { d_->choose(0); forceActiveFocus(); }
void TerminalView::layout() { d_->layout(); }
void TerminalView::paint(QPainter *p) { d_->paint(*p); }
QImage TerminalView::snapshot() {
    d_->refresh(); QImage image(int(width()), int(height()), QImage::Format_RGB32); image.fill(Qt::white);
    QPainter p(&image); paint(&p); return image;
}
void TerminalView::settings() { d_->settings(); }
void TerminalView::usb_settings() { d_->usb_page(); }
bool TerminalView::usb_settings_open() const { return d_->overlay == Private::Overlay::Usb; }
bool TerminalView::wifi_settings_open() const { return d_->overlay == Private::Overlay::Wifi; }
void TerminalView::select_terminal(int index) { if (index < 0 || index >= TERMINALS) throw std::out_of_range("Terminal number"); d_->choose(index); }
bool TerminalView::open_program(const std::vector<std::string> &command) {
    if (command.empty()) return false;
    auto resolved = command;
    resolved[0] = QStandardPaths::findExecutable(QString::fromStdString(command[0])).toStdString();
    if (resolved[0].empty()) { d_->tell("Program not found or not executable"); return false; }
    for (int index = 0; index < TERMINALS; ++index) if (!d_->sessions[index]) {
        d_->choose(index, resolved); return true;
    }
    d_->tell("All nine terminals are open; close one before launching another program"); return false;
}
void TerminalView::prepare_sleep() {
    d_->cancel_pointer();
    d_->usb.quiesce();
    for (const auto &release : d_->input.reset())
        if (release.terminal >= 0 && release.terminal < TERMINALS && d_->sessions[release.terminal])
            d_->sessions[release.terminal]->key(release);
    d_->sleep_indicator = true;
    update();
}
void TerminalView::redraw() {
    d_->sleep_indicator = false;
    d_->cancel_pointer();
    if (d_->usb.typewriter()) d_->usb.pause();
    for (const auto &release : d_->input.reset()) if (release.terminal >= 0 && release.terminal < TERMINALS && d_->sessions[release.terminal]) d_->sessions[release.terminal]->key(release);
    d_->layout(); forceActiveFocus(); update();
}
void TerminalView::pause_usb() { d_->usb.quiesce(); }
void TerminalView::send_text(std::string_view text) { if (d_->sessions[d_->active]) d_->sessions[d_->active]->send(text); }
int TerminalView::active_terminal() const { return d_->active; }
int TerminalView::terminal_count() const { return d_->count(); }
bool TerminalView::bottom_bar() const { return d_->prefs.bottom_bar(); }
bool TerminalView::settings_open() const { return d_->overlay == Private::Overlay::Settings || d_->overlay == Private::Overlay::Shortcuts || d_->overlay == Private::Overlay::Usb || d_->overlay == Private::Overlay::Wifi || d_->overlay == Private::Overlay::Licenses; }
bool TerminalView::licenses_open() const { return d_->overlay == Private::Overlay::Licenses; }
bool TerminalView::unicode_keyboard_open() const { return d_->overlay == Private::Overlay::Unicode; }
bool TerminalView::quit_confirmation_open() const { return d_->overlay == Private::Overlay::Quit; }
bool TerminalView::sleep_indicator_visible() const { return d_->sleep_indicator; }
void TerminalView::keyPressEvent(QKeyEvent *event) { d_->guarded([&] { d_->key(*event); }); event->accept(); }
void TerminalView::keyReleaseEvent(QKeyEvent *event) { d_->guarded([&] { d_->key(*event); }); event->accept(); }
void TerminalView::focusOutEvent(QFocusEvent *event) {
    d_->guarded([&] {
        d_->cancel_pointer();
        if (d_->usb.typewriter()) d_->usb.pause();
        if (d_->gesture == Private::Gesture::Pinch) { d_->zoom(d_->pinch_pixels); }
        d_->gesture = Private::Gesture::None; d_->touch_id = -1;
    });
    d_->guarded([&] { for (const auto &release : d_->input.reset()) if (release.terminal >= 0 && release.terminal < TERMINALS && d_->sessions[release.terminal]) d_->sessions[release.terminal]->key(release); });
    QQuickPaintedItem::focusOutEvent(event);
}
void TerminalView::inputMethodEvent(QInputMethodEvent *event) {
    if (d_->overlay == Private::Overlay::Usb) { d_->usb.insert(event->commitString()); update(); }
    if (d_->overlay == Private::Overlay::Shortcuts) { d_->shortcuts.insert(event->commitString()); update(); }
    if (d_->overlay == Private::Overlay::None) d_->guarded([&] { const auto bytes = event->commitString().toUtf8(); send_text({bytes.constData(), size_t(bytes.size())}); });
    event->accept();
}
// Qt Quick delivers pen input to ordinary items as synthesized mouse events.
// Keep that path equivalent to direct tablet events, including Shift selection.
void TerminalView::mousePressEvent(QMouseEvent *event) { forceActiveFocus(); d_->guarded([&] { d_->pointing(event->type(), event->position(), event->modifiers()); }); event->accept(); }
void TerminalView::mouseDoubleClickEvent(QMouseEvent *event) { mousePressEvent(event); }
void TerminalView::mouseMoveEvent(QMouseEvent *event) { d_->guarded([&] { d_->pointing(event->type(), event->position(), event->modifiers()); }); event->accept(); }
void TerminalView::mouseReleaseEvent(QMouseEvent *event) { d_->guarded([&] { d_->pointing(event->type(), event->position(), event->modifiers()); }); event->accept(); }
void TerminalView::mouseUngrabEvent() { d_->guarded([&] { d_->cancel_pointer(); }); }
void TerminalView::touchEvent(QTouchEvent *event) { forceActiveFocus(); d_->guarded([&] { d_->touch(*event); }); event->accept(); }
void TerminalView::wheelEvent(QWheelEvent *event) { d_->guarded([&] { d_->wheel(*event); }); event->accept(); }
bool TerminalView::event(QEvent *event) {
    if (event->type() == QEvent::TabletPress || event->type() == QEvent::TabletMove || event->type() == QEvent::TabletRelease) {
        auto *tablet = static_cast<QTabletEvent *>(event);
        if (event->type() == QEvent::TabletPress) forceActiveFocus();
        d_->guarded([&] { d_->pointing(tablet->type(), tablet->position(), tablet->modifiers()); });
        event->accept(); return true;
    }
    return QQuickPaintedItem::event(event);
}
int TerminalView::font_pixels() const { return d_->pixels; }
int TerminalView::text_darkness() const { return d_->darkness; }
int TerminalView::minimum_contrast() const { return d_->contrast; }
int TerminalView::update_profile() const { return d_->update_policy; }
int TerminalView::input_method() const { return d_->prefs.input_method(); }
QByteArray TerminalView::clipboard_text() const { return d_->clipboard.text(); }
}
