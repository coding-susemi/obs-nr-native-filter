# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — pacing, telemetry, and backoff (Wave 1: Todos 2-3).
#
# Todo 2 adds DisplayLockedPacing, DeadlineWait, FenceEventWait, FgRecoveryBudget,
# and GpuOverloadGuard. Todo 3 adds ScanoutTelemetry, LivePresentationTiming,
# CaptureHalfRate, and ContentDedup. Todos append their presenter sources to
# VEYRA_PACING_SOURCES and register their test targets here; VeyraPort.cmake
# fans the sources out to the K-1 targets.

set(VEYRA_PACING_SOURCES "")
set(VEYRA_PACING_TEST_SOURCES "")
