// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "vfg_hud_lock.h"
#include "SubtitleHoldRule.h"

namespace nr::fg::vfg {
// Created by the pair owner even in subtitle-only mode. Tracking state is
// sequential; display only reads the immutable pair supplied by its ticket.
class VfgSubtitleHold final {
    guards::Context& ctx_;
    overlay::Zone zone_;
    overlay::Rule rule_;
    guards::Size size_, blocks_, grid_;
    guards::Pipeline track_, fill_, compose_;
    guards::Texture counts_, memory_[2], accept_, crisp_, moves_, moving_, history_, zoneCopy_;
public:
    explicit VfgSubtitleHold(guards::Context&);
    void allocate(guards::Pair&);
    void prepare(guards::Command, guards::Pair&, bool resetHistory);
    void compose(guards::Command, const guards::Pair&, float phase);
};
}
