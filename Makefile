LLAMA ?= $(HOME)/.local/opt/llama.cpp
# fish hands over LLAMA=~/llama.cpp with the ~ still in it
override LLAMA := $(patsubst ~/%,$(HOME)/%,$(LLAMA))
BUILD = g++ -std=c++20 -O2 -Wall -Wextra -Wno-misleading-indentation -I$(LLAMA)/include -I$(LLAMA)/ggml/include
LINK = -L$(LLAMA)/build/bin -lllama -lggml -lggml-base -Wl,-rpath,$(LLAMA)/build/bin

halt: halt.cpp
	$(BUILD) -o $@ $< $(LINK)

# make check MODEL=some.gguf
check: tests/exact.cpp halt
	$(BUILD) -o exact $< $(LINK) && ./exact $(MODEL) cases/first.txt && python3 tests/session.py $(MODEL)
