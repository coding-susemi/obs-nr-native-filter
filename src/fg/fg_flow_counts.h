// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "fg_ipc.h"

namespace nr::fg {
struct FlowCounts {
    uint64_t eligible{}, hits{}, reused{};
    void observe(const ipc::FlowSample& pair) {
        if (pair.provenance == ipc::FlowProvenance::DedupReused) {
            ++reused;
        } else {
            ++eligible;
            if (pair.hasSharedMv) ++hits;
        }
    }
};
}
