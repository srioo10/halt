LLAMA ?= $(HOME)/.local/opt/llama.cpp
halt: halt.cpp
	g++ -std=c++20 -O2 -Wall -Wextra -Wno-misleading-indentation -o $@ $< -I$(LLAMA)/include -I$(LLAMA)/ggml/include -L$(LLAMA)/build/bin -lllama -lggml -lggml-base -Wl,-rpath,$(LLAMA)/build/bin
