CUDA ?= /opt/cuda
ARCH ?= sm_120
BUILD ?= ../../build/qwen
NVCC := $(CUDA)/bin/nvcc

.PHONY: check ptx memcheck

$(BUILD):
	mkdir -p $@

$(BUILD)/qwen_kernels.cuh: ../../loadqwen.ylc extract_kernels.py | $(BUILD)
	python3 extract_kernels.py $< $@

$(BUILD)/check_kernels: check_kernels.cu $(BUILD)/qwen_kernels.cuh
	$(NVCC) -std=c++17 -arch=$(ARCH) -I$(BUILD) $< -o $@

check: $(BUILD)/check_kernels
	$(BUILD)/check_kernels

# PTX can be loaded through cuModuleLoadData in the YLC driver layer.
ptx: $(BUILD)/qwen_kernels.cuh
	$(NVCC) -std=c++17 -arch=$(ARCH) -x cu --ptx $< -o $(BUILD)/kernels.ptx

memcheck: $(BUILD)/check_kernels
	$(CUDA)/bin/compute-sanitizer --tool memcheck --error-exitcode 1 $<
