#pragma once
#include "ui/controls/text_field.h"
#include <QMouseEvent>

namespace kobalt::library {
class LibrarySearchEdit final : public ui::TextField
{
public:
    using TextField::TextField;

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        // The canvas forwards taps as mouse events. Qt only assigns click
        // focus automatically for a spontaneous mouse press.
        setFocus(Qt::MouseFocusReason);
        TextField::mousePressEvent(event);
    }
};
} // namespace kobalt::library
