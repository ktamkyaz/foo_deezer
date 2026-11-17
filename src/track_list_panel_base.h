#pragma once

#include "foodeez.h"

namespace foodeez {

class TrackListPanelBase : public CWindowImpl<TrackListPanelBase> {
public:
    virtual std::u8string panel_name() const = 0;
    virtual void on_refresh() {}

protected:
    CListViewCtrl list_;
};

} // namespace foodeez
