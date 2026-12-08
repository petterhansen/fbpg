#pragma once

#include <QComboBox>
#include <QWheelEvent>

// A combo box that ignores the mouse wheel unless it has keyboard focus.
// Plain QComboBox changes its value when the wheel passes over it, which
// made scrolling the stage list silently change recipes and regenerate the
// whole layout on every tick. Ignored wheel events go to the parent, so the
// surrounding scroll area still scrolls.
class NoWheelComboBox : public QComboBox {
public:
    explicit NoWheelComboBox(QWidget* parent = nullptr) : QComboBox(parent) {
        setFocusPolicy(Qt::StrongFocus); // don't take focus from the wheel
    }

protected:
    void wheelEvent(QWheelEvent* event) override {
        if (hasFocus()) {
            QComboBox::wheelEvent(event);
        } else {
            event->ignore();
        }
    }
};
