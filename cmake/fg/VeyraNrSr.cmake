# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — NR fine-tune/temporal and SR/upscale (Wave 2: Todos 8-9).
#
# Todo 8 adds NrResidualComposite/Parity/NrTemporal/NrHold/NrReuse DXIL shaders
# and port code into nr_core/nr_stabilize/nr_model; Todo 9 adds the D3D11<->D3D12
# interop 1:1 Deblur, NIS, Lanczos2, SmartSR, and PresentBlit paths. Existing
# FXC cs_5_0 shaders stay untouched; new SM6.0 DXIL targets are declared here.
# Todos append sources to VEYRA_NRSR_SOURCES; VeyraPort.cmake fans them out.

set(VEYRA_NRSR_SOURCES "")
set(VEYRA_NRSR_SHADER_TARGETS "")
