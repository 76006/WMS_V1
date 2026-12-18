#include "ui/widgets/ComboBoxSizing.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QCompleter>
#include <QEvent>
#include <QScreen>
#include <QStyle>

namespace {

void fitPopup(QWidget *popup, QComboBox *combo, QAbstractItemView *view, int column)
{
    const QRect screen = combo->screen()->availableGeometry();
    const auto margins = popup->contentsMargins();
    const int scrollBar = view->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, view);
    const int contentWidth = view->sizeHintForColumn(column) + margins.left() + margins.right()
                             + 2 * view->frameWidth() + scrollBar;
    const int width = qMin(screen.width(), qMax(combo->width(), contentWidth));
    int left = combo->mapToGlobal(QPoint(0, 0)).x();
    if (combo->layoutDirection() == Qt::RightToLeft) left += combo->width() - width;
    const QRect geometry(qBound(screen.left(), left, screen.right() - width + 1),
                         popup->y(), width, popup->height());
    if (popup->geometry() != geometry) popup->setGeometry(geometry);
}

class ComboBoxSizingFilter final : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *object, QEvent *event) override
    {
        if (event->type() == QEvent::Polish) {
            if (auto *combo = qobject_cast<QComboBox *>(object)) {
                auto policy = combo->sizePolicy();
                policy.setHorizontalPolicy(QSizePolicy::Expanding);
                combo->setSizePolicy(policy);
            }
        } else if (event->type() == QEvent::Show || event->type() == QEvent::Resize) {
            auto *popup = qobject_cast<QWidget *>(object);
            if (!popup || popup->windowType() != Qt::Popup || !popup->isVisible()) return false;

            // The arrow opens a child popup. Search suggestions use a separate popup
            // whose focus proxy points back to the editable combo.
            if (auto *combo = qobject_cast<QComboBox *>(popup->parentWidget())) {
                auto *view = combo->view();
                if (view->window() == popup) fitPopup(popup, combo, view, combo->modelColumn());
            } else if (auto *view = qobject_cast<QAbstractItemView *>(popup)) {
                auto *combo = qobject_cast<QComboBox *>(popup->focusProxy());
                if (combo && combo->completer() && combo->completer()->popup() == view) {
                    fitPopup(popup, combo, view, combo->completer()->completionColumn());
                }
            }
        }
        return false;
    }
};
}

void ComboBoxSizing::install(QApplication &application)
{
    application.installEventFilter(new ComboBoxSizingFilter(&application));
}
