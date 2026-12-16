# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — pre/post-FG guards and HDR SR shaders (Wave 2: Todos 6-7, 9).
#
# Todo 6 adds HudLock + SubtitleHold with their DXIL headers (-Fh);
# Todo 7 adds FgAntiFlicker + BorderGuard with their DXIL headers (-Fh);
# Todo 9 adds the NIS/Lanczos2/SmartSR/HdrVideoSrRestore/PresentBlit DXIL set.
# Todos append presenter sources to VEYRA_GUARDS_SOURCES and register shader
# targets here; VeyraPort.cmake fans the sources out to the K-1 targets.

set(VEYRA_GUARDS_SOURCES "")
set(VEYRA_GUARDS_SHADER_TARGETS "")
