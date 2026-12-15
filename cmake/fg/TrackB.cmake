# SPDX-License-Identifier: GPL-3.0-only
# Track B: TRT 10.8 RIFE 4.26 builder & RifeTrtBackend targets.
set(OBS_NR_CUDA_INCLUDE "" CACHE PATH "Optional CUDA 12 include directory")
set(OBS_NR_TRT_INCLUDE "" CACHE PATH "Optional TensorRT 10.8 include directory")
set(OBS_NR_TRT_LIB "" CACHE FILEPATH "Optional TensorRT nvinfer_10 import library")
set(OBS_NR_TRT_BIN "" CACHE PATH "Optional TensorRT 10.8 runtime DLL directory")
set(OBS_NR_RIFE_DIR "" CACHE PATH "Optional built RIFE 4.26 engine/manifest directory")
