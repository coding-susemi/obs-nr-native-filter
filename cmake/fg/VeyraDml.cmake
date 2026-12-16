# SPDX-License-Identifier: GPL-3.0-only
# Veyra 2.2.5 port — DirectML/ONNX Runtime VFG (Wave 1-2: Todos 4-5).
#
# Todo 4 adds the DML/ORT loader and ONNX builders with 10 DXIL headers;
# Todo 5 adds VfgDmlBackend and VfgAmpereCompat. Both read the official
# Microsoft.AI.DirectML 1.15.4 and Microsoft.ML.OnnxRuntime.DirectML 1.24.4
# build-time headers through OBS_ORT_DML_ROOT (see provenance/sdk-lock.json).
# The header cache is gitignored (deps/ort-dml) and never bundled in a ZIP.

set(OBS_ORT_DML_ROOT "" CACHE PATH "DirectML 1.15.4 + ONNX Runtime 1.24.4 header cache root")

set(VEYRA_DML_SOURCES "")
set(VEYRA_DML_INCLUDE_DIRS "")
if(OBS_ORT_DML_ROOT)
  set(_veyra_dml_inc "${OBS_ORT_DML_ROOT}/dml/include")
  set(_veyra_ort_inc "${OBS_ORT_DML_ROOT}/ort/build/native/include")
  if(EXISTS "${_veyra_dml_inc}/DirectML.h" AND EXISTS "${_veyra_ort_inc}/onnxruntime_c_api.h")
    set(VEYRA_DML_INCLUDE_DIRS "${_veyra_dml_inc}" "${_veyra_ort_inc}")
  else()
    message(WARNING "OBS_ORT_DML_ROOT is set but DirectML.h / onnxruntime_c_api.h were not found under ${OBS_ORT_DML_ROOT}")
  endif()
endif()
