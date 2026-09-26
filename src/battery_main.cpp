#include "rmt/battery.hpp"
#include <QCoreApplication>
#include <cstdio>
#include <cstring>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    bool percentage = false, prompt = false;
    if (argc == 2 && (std::strcmp(argv[1], "--percentage") == 0 || std::strcmp(argv[1], "--short") == 0))
        percentage = true;
    else if (argc == 2 && std::strcmp(argv[1], "--prompt") == 0) prompt = true;
    else if (argc != 1) {
        std::fputs("Usage: inkline-battery [--percentage|--prompt]\n", stderr);
        return 2;
    }
    const auto battery = rmt::read_battery();
    const auto modem = rmt::read_modem();
    const auto output = (prompt ? battery.percentage() + " · " + modem.compact() :
                         percentage ? battery.percentage() : battery.report() + "\n" + modem.compact()).toUtf8();
    std::printf("%s\n", output.constData());
    return percentage || prompt || battery.available() ? 0 : 1;
}
