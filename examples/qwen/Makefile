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

$(BUILD)/check_%: check_%.cu instruct_kernels.cu | $(BUILD)
	$(NVCC) -std=c++17 -arch=$(ARCH) $< -o $@

CHECKS := $(BUILD)/check_kernels $(BUILD)/check_sampling $(BUILD)/check_projections $(BUILD)/check_attention

check: $(CHECKS)
	@set -e; for test in $^; do "$$test"; done

# PTX can be loaded through cuModuleLoadData in the YLC driver layer.
ptx: $(BUILD)/qwen_kernels.cuh
	$(NVCC) -std=c++17 -arch=$(ARCH) -x cu --ptx $< -o $(BUILD)/kernels.ptx

memcheck: $(CHECKS)
	@set -e; for test in $^; do $(CUDA)/bin/compute-sanitizer --tool memcheck --error-exitcode 1 "$$test"; done

.PHONY: profile
$(BUILD)/profile: profile.cu instruct_kernels.cu | $(BUILD)
	$(NVCC) -std=c++17 -arch=$(ARCH) $< -lcublas -o $@

profile: $(BUILD)/profile
	$<
