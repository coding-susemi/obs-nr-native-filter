// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

namespace nr::obs_adapter {
struct ReuseDiagnostics {
    uint64_t total{}, lastLogEpoch{};
    bool first_in_epoch(uint64_t epoch, bool& counted) {
        if (counted) return false;
        counted=true;
        ++total;
        if (epoch<=lastLogEpoch) return false;
        lastLogEpoch=epoch;
        return true;
    }
};
}
