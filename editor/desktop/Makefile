# Run make -C editor/desktop HELIOS=/absolute/path/to/new_browser
NUTEX ?= ../../nutex
OUT := ../../build/desktop
RUNTIME := browser nb-renderer nb-network nb-gpu
.PHONY: all
all: $(OUT)/preview
	test -x "$(HELIOS)/browser" && test -x "$(NUTEX)"
	mkdir -p $(OUT)/payload
	cp $(addprefix $(HELIOS)/,$(RUNTIME)) $(OUT)/payload/
	cp $(OUT)/preview $(OUT)/payload/
	cp "$(NUTEX)" $(OUT)/payload/nutex
	sed "s/^export //" ../static/glyphs.js > $(OUT)/glyphs.js
	sed "/^<script>$$/r $(OUT)/glyphs.js" app.html > $(OUT)/payload/bundle.html
	$(CC) -O2 -Wall -Wextra -Werror -s -Wa,-I$(OUT)/payload app.c payload.S -o $(OUT)/nutex-editor $$(pkg-config --cflags --libs gio-2.0)

$(OUT)/preview: preview.c
	mkdir -p $(OUT)
	$(CC) -Wall -Wextra -Werror -O2 -o $@ $< $$(pkg-config --cflags --libs poppler-glib libpng) -lm

.PHONY: check
check:
	sh check.sh "$(abspath $(NUTEX))"
