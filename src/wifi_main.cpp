#include "rmt/wifi.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTextStream>
#include <algorithm>
#include <array>
#include <cstdio>
#include <iostream>
#include <signal.h>
#include <stdexcept>
#include <termios.h>
#include <unistd.h>

using rmt::wifi::Client;
using rmt::wifi::Network;
using rmt::wifi::Security;

namespace {
termios interrupted_terminal{};
volatile sig_atomic_t echo_disabled = 0;
void restore_echo_and_exit(int signal) {
    if (echo_disabled) ::tcsetattr(STDIN_FILENO, TCSANOW, &interrupted_terminal);
    ::_exit(128 + signal);
}

class EchoGuard {
public:
    explicit EchoGuard(bool requested) {
        if (!requested || !::isatty(STDIN_FILENO) || ::tcgetattr(STDIN_FILENO, &saved_) != 0) return;
        const int handled_signals[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
        struct sigaction action{}; action.sa_handler = restore_echo_and_exit; sigemptyset(&action.sa_mask);
        for (int index = 0; index < 4; ++index) {
            if (::sigaction(handled_signals[index], &action, &previous_[size_t(index)]) != 0) {
                while (index-- > 0) ::sigaction(handled_signals[index], &previous_[size_t(index)], nullptr);
                return;
            }
        }
        interrupted_terminal = saved_; echo_disabled = 1;
        auto hidden = saved_; hidden.c_lflag &= ~ECHO;
        if (::tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden) == 0) active_ = true;
        else restore_handlers();
    }
    ~EchoGuard() {
        if (active_) ::tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_);
        restore_handlers();
    }
    EchoGuard(const EchoGuard &) = delete;
    EchoGuard &operator=(const EchoGuard &) = delete;
private:
    termios saved_{};
    std::array<struct sigaction, 4> previous_{};
    bool active_ = false;
    void restore_handlers() {
        if (!echo_disabled && !active_) return;
        echo_disabled = 0;
        const int handled_signals[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
        for (int index = 0; index < 4; ++index) ::sigaction(handled_signals[index], &previous_[size_t(index)], nullptr);
        active_ = false;
    }
};

void usage() {
    std::cout <<
        "Usage: inkline-wifi status [--json]\n"
        "       inkline-wifi list [--json] [--cached]\n"
        "       inkline-wifi pick\n"
        "       inkline-wifi connect [--open|--password-stdin] SSID\n"
        "       inkline-wifi disconnect\n"
        "       inkline-wifi forget --yes SSID\n\n"
        "Scanning and switching saved networks do not write storage. Adding or\n"
        "forgetting a network deliberately updates the firmware Wi-Fi file once.\n";
}

QString input_line(const QString &prompt, bool hidden = false) {
    std::cerr << prompt.toStdString(); std::cerr.flush();
    EchoGuard echo(hidden);
    std::string value; std::getline(std::cin, value);
    if (hidden && ::isatty(STDIN_FILENO)) std::cerr << '\n';
    if (!std::cin && value.empty()) throw std::runtime_error("Could not read input.");
    return QString::fromUtf8(value);
}

QJsonObject json(const Network &item) {
    return {{"ssid", item.ssid}, {"bssid", item.bssid}, {"signal", item.signal},
            {"frequency", item.frequency}, {"security", Client::security_name(item.security)},
            {"supported", item.security != Security::Unsupported}, {"saved", item.saved_id >= 0},
            {"saved_id", item.saved_id}, {"current", item.current}};
}

void print_networks(const std::vector<Network> &items, bool as_json) {
    if (as_json) {
        QJsonArray array; for (const auto &item : items) array.append(json(item));
        std::cout << QJsonDocument(array).toJson(QJsonDocument::Compact).constData() << '\n'; return;
    }
    int index = 1;
    for (const auto &item : items) {
        const QString signal = item.signal <= -100 ? "saved" : QString("%1 dBm").arg(item.signal);
        std::cout << index++ << ". " << (item.current ? "* " : "  ") << item.ssid.toStdString()
                  << "  [" << Client::security_name(item.security).toStdString() << ", " << signal.toStdString()
                  << (item.saved_id >= 0 ? ", saved" : "") << "]\n";
    }
}

const Network &find_network(const std::vector<Network> &items, const QString &ssid) {
    const auto found = std::find_if(items.begin(), items.end(), [&](const Network &item) { return item.ssid == ssid; });
    if (found == items.end()) throw std::runtime_error("Network was not found. Run inkline-wifi list first.");
    return *found;
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        QStringList arguments = app.arguments(); arguments.removeFirst();
        const bool as_json = arguments.removeAll("--json") > 0;
        const bool cached = arguments.removeAll("--cached") > 0;
        const bool password_stdin = arguments.removeAll("--password-stdin") > 0;
        const bool open = arguments.removeAll("--open") > 0;
        const bool yes = arguments.removeAll("--yes") > 0;
        if (arguments.isEmpty() || arguments[0] == "help" || arguments[0] == "--help" || arguments[0] == "-h") { usage(); return 0; }
        const QString action = arguments.takeFirst(); Client client;
        if (action == "status") {
            const auto state = client.status();
            if (as_json) {
                std::cout << QJsonDocument(QJsonObject{{"state", state.state}, {"ssid", state.ssid},
                    {"address", state.address}, {"saved_id", state.saved_id}}).toJson(QJsonDocument::Compact).constData() << '\n';
            } else std::cout << "State: " << state.state.toStdString() << "\nNetwork: " << state.ssid.toStdString()
                             << "\nAddress: " << state.address.toStdString() << '\n';
        } else if (action == "list") {
            if (!arguments.isEmpty()) throw std::runtime_error("list takes no network name.");
            print_networks(client.networks(!cached), as_json);
        } else if (action == "pick") {
            if (!arguments.isEmpty()) throw std::runtime_error("pick takes no arguments.");
            const auto items = client.networks(true); print_networks(items, false);
            bool ok = false; const int choice = input_line("Network number: ").toInt(&ok);
            if (!ok || choice < 1 || choice > int(items.size())) throw std::runtime_error("Invalid network number.");
            const auto &item = items[size_t(choice - 1)];
            if (item.current) { std::cout << "Already connected.\n"; return 0; }
            if (item.saved_id >= 0) client.connect_saved(item.saved_id, item.ssid);
            else if (item.security == Security::Open) client.connect_new(item.ssid, item.security, {});
            else if (item.security == Security::Personal) client.connect_new(item.ssid, item.security, input_line("Wi-Fi password: ", true));
            else throw std::runtime_error("That network uses an unsupported security mode.");
            std::cout << "Connected to " << item.ssid.toStdString() << ".\n";
        } else if (action == "connect") {
            if (arguments.size() != 1 || (open && password_stdin)) throw std::runtime_error("connect requires one SSID and one security choice.");
            const QString ssid = arguments[0]; const auto items = client.networks(false); const auto &item = find_network(items, ssid);
            if (item.saved_id >= 0) client.connect_saved(item.saved_id, ssid);
            else if (open) client.connect_new(ssid, Security::Open, {});
            else if (password_stdin) client.connect_new(ssid, Security::Personal, input_line({}, false));
            else throw std::runtime_error("Use --password-stdin so the password does not enter shell history, or --open for an open network.");
            if (as_json) std::cout << "{\"ok\":true}\n"; else std::cout << "Connected to " << ssid.toStdString() << ".\n";
        } else if (action == "disconnect") {
            if (!arguments.isEmpty()) throw std::runtime_error("disconnect takes no arguments."); client.disconnect();
            if (as_json) std::cout << "{\"ok\":true}\n"; else std::cout << "Wi-Fi disconnected.\n";
        } else if (action == "forget") {
            if (!yes || arguments.size() != 1) throw std::runtime_error("Forgetting writes the saved Wi-Fi file. Use: inkline-wifi forget --yes SSID");
            client.forget(arguments[0]);
            if (as_json) std::cout << "{\"ok\":true}\n"; else std::cout << "Forgot " << arguments[0].toStdString() << ".\n";
        } else throw std::runtime_error("Unknown action. Run inkline-wifi --help.");
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "inkline-wifi: " << error.what() << '\n'; return 1;
    }
}
