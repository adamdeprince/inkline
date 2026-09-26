#ifndef RMT_WIFI_SETTINGS_HPP
#define RMT_WIFI_SETTINGS_HPP

#include "rmt/input.hpp"
#include "rmt/wifi.hpp"
#include <QPainter>
#include <QProcess>
#include <functional>

namespace rmt {

// Wi-Fi settings. Scans and connection state live only in RAM. The helper
// writes wpa_supplicant's configuration only after an explicit new-network or
// Forget confirmation.
class WifiSettings : public QObject {
public:
    enum Result { Stay, Back, Done, Main, Shortcuts };
    explicit WifiSettings(std::function<void()> changed, const QString &directory = {});
    ~WifiSettings() override;
    void open();
    void close();
    void paint(QPainter &painter, const QRectF &panel);
    Result key(const MappedInput &event);
    Result click(const QPointF &point);
    void scroll(qreal pixels);
    bool busy() const { return process_.state() != QProcess::NotRunning; }
    int network_count() const { return int(networks_.size()); }
private:
    enum class Action { None, List, Connect, Forget };
    std::function<void()> changed_;
    QString program_, message_, password_, action_ssid_;
    std::vector<wifi::Network> networks_;
    QProcess process_;
    QRectF panel_;
    Action action_ = Action::None;
    int focus_ = 0, selected_ = 0, first_ = 0;
    bool open_ = false, password_page_ = false, confirm_new_ = false, confirm_forget_ = false;

    QRectF network_box(int visible_index) const;
    QRectF control(int index) const;
    QRectF password_box() const;
    int visible_rows() const;
    int control_count() const { return 8; }
    int total_focus() const { return int(networks_.size()) + control_count(); }
    void refresh();
    void start(Action action, const QStringList &arguments, const QByteArray &input = {});
    void finished(int exit_code, QProcess::ExitStatus status);
    void parse_list(const QByteArray &output);
    void clamp_focus();
    void connect_selected();
    void forget_selected();
    Result activate();
};
}
#endif
