# Run make -C editor/desktop HELIOS=/absolute/path/to/new_browser
NUTEX ?= ../../nutex
OUT := ../../build/desktop
RUNTIME := browser nb-renderer nb-network nb-gpu
LIBS := libavcodec.so.63 libavformat.so.63 libavutil.so.61 libswresample.so.7 libswscale.so.10
.PHONY: all
all: $(OUT)/preview
	test -x "$(HELIOS)/browser" && test -x "$(NUTEX)"
	mkdir -p $(OUT)/payload/ffmpeg/lib
	cp $(addprefix $(HELIOS)/,$(RUNTIME)) $(OUT)/payload/
	cp $(addprefix $(HELIOS)/ffmpeg/lib/,$(LIBS)) $(OUT)/payload/ffmpeg/lib/
	cp $(OUT)/preview $(OUT)/payload/
	cp "$(NUTEX)" $(OUT)/payload/nutex
	PAYLOAD=$(abspath $(OUT)/payload) rustc --edition=2021 -O -Dwarnings -C strip=symbols app.rs -o $(OUT)/nutex-editor

$(OUT)/preview: preview.c
	mkdir -p $(OUT)
	$(CC) -Wall -Wextra -Werror -O2 -o $@ $< $$(pkg-config --cflags --libs poppler-glib) -lm
