// SPDX-License-Identifier: GPL-3.0-only
#include "fg_vfg_session.h"
#include "fg_backend.h"
#include "vfg_reflex.h"

#include <cstdio>
#include <stdexcept>

namespace {
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}
} // namespace

int main()
{
    try {
        Session s{};
        expect(validate_session_header(s), "default session header valid");
        expect(s.sessionVersion == 8 && max_pair_subframes == 7, "Session v8 with seven subframes");
        s.backend = Backend::RifeTrt;
        s.multiplier = 4;
        s.prioritySplitMode = 2;
        s.cudaGraphEnabled = 1;
        expect(validate_session_header(s), "RifeTrt prioritySplitMode=2 valid");
        expect(d3d_queue_priority_for_mode(0, false) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, "mode 0 queue normal");
        expect(d3d_queue_priority_for_mode(1, false) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "mode 1 queue high");
        expect(d3d_queue_priority_for_mode(s.prioritySplitMode, false) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            "mode 2 queue normal");
        expect(d3d_queue_priority_for_mode(s.prioritySplitMode, true) == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
            "mode 2 overrides legacy high queue priority");
        expect(d3d_queue_priority_for_mode(3, false) == D3D12_COMMAND_QUEUE_PRIORITY_HIGH, "mode 3 queue high");
        expect(cuda_stream_priority_for_mode(0) == 0 && cuda_stream_priority_for_mode(s.prioritySplitMode) == 0,
            "mode 0/2 cuda normal");
        expect(cuda_stream_priority_for_mode(1) < 0 && cuda_stream_priority_for_mode(3) < 0, "mode 1/3 cuda high");
        std::printf("PASS vfg_presenter contract checks verified\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
