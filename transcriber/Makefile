# Waveglass Transcriber build. It needs whisper.cpp's source:
#
#   git clone --depth 1 --branch v1.9.6 https://github.com/ggml-org/whisper.cpp
#   make                                  builds build/waveglass-transcriber (and whisper.cpp, once)
#   make WHISPER=/path/to/whisper.cpp
#   make WHISPER_CMAKE=-DGGML_CUDA=ON     with an NVIDIA card (needs the CUDA toolkit)
#
# install.sh does all of this, and fetches the model.

WHISPER ?= whisper.cpp
WHISPER_CMAKE ?=
CC      ?= cc
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wshadow
WBUILD  := $(WHISPER)/build
WLIB    := $(WBUILD)/src/libwhisper.a
BIN     := build/waveglass-transcriber

all: $(BIN)

$(WLIB):
	@test -f $(WHISPER)/include/whisper.h || { echo "whisper.cpp not found at $(WHISPER). Clone it there (see the top of this Makefile), or pass WHISPER=..."; exit 1; }
	cmake -S $(WHISPER) -B $(WBUILD) -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
	  -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF $(WHISPER_CMAKE)
	cmake --build $(WBUILD) -j

$(BIN): transcriber.c ../src/json.c ../src/json.h $(WLIB)
	mkdir -p build
	$(CC) -std=gnu11 $(WARN) $(CFLAGS) -I$(WHISPER)/include -I$(WHISPER)/ggml/include $(LDFLAGS) -o $@ transcriber.c ../src/json.c \
	  -Wl,--start-group $(WLIB) $$(find $(WBUILD)/ggml -name '*.a') -Wl,--end-group \
	  $$(test -d /usr/local/cuda/lib64 && echo -L/usr/local/cuda/lib64 -lcudart -lcublas -lcuda) \
	  -lssl -lcrypto -lstdc++ -fopenmp -lpthread -lm -ldl

clean:
	rm -r -f build

.PHONY: all clean
