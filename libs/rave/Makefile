PYTHON ?= python3
TORCH ?= $(shell $(PYTHON) -c 'import torch; print(torch.__path__[0])')

librave.so: rave.cpp
	$(CXX) -std=c++17 -O2 -fPIC -shared -pthread -I$(TORCH)/include -I$(TORCH)/include/torch/csrc/api/include $< -L$(TORCH)/lib -Wl,-rpath,$(TORCH)/lib -ltorch_cpu -lc10 -lsamplerate -o $@
