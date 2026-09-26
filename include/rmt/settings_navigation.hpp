#ifndef RMT_SETTINGS_NAVIGATION_HPP
#define RMT_SETTINGS_NAVIGATION_HPP
#include <QPainter>

namespace rmt {
// Shared geometry, labels and active/focus styling for every settings page.
struct SettingsNavigation {
    enum Item { Main, Shortcuts, Usb, Wifi, Done, Count };
    static QRectF button(const QRectF &panel, int index) {
        const qreal width = (panel.width() - 44 - 4 * 10) / Count;
        return {panel.left() + 22 + index * (width + 10), panel.bottom() - 70, width, 48};
    }
    static int hit(const QRectF &panel, const QPointF &point) {
        for (int i = 0; i < Count; ++i) if (button(panel, i).contains(point)) return i;
        return -1;
    }
    static void paint(QPainter &p, const QRectF &panel, int active, int focus = -1) {
        const QString names[] = {"Main", "Shortcuts", "USB", "Wi-Fi", "Done"};
        p.save();
        QFont font("Noto Sans"); font.setPixelSize(21);
        for (int i = 0; i < Count; ++i) {
            const bool chosen = i == active;
            const auto box = button(panel, i);
            p.fillRect(box, chosen ? Qt::black : Qt::white);
            p.setPen(QPen(Qt::black, 1)); p.setBrush(Qt::NoBrush); p.drawRect(box);
            p.setPen(chosen ? Qt::white : Qt::black);
            font.setBold(chosen); p.setFont(font);
            p.drawText(box.adjusted(4, 0, -4, 0), Qt::AlignCenter, names[i]);
            if (i == focus) { p.setPen(QPen(chosen ? Qt::white : Qt::black, 2, Qt::DashLine)); p.drawRect(box.adjusted(4, 4, -4, -4)); }
        }
        p.restore();
    }
};
}
#endif
