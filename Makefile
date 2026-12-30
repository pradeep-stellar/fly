SHELL := /bin/sh

SOURCE_ROOT := $(CURDIR)
MANIFEST    ?= $(SOURCE_ROOT)/fly.modules
# Prefer ftlc when it is on PATH. Force clang with: FLY_CC=clang make
FLY_CC      ?= $(shell command -v ftlc >/dev/null 2>&1 && echo ftlc || echo clang)
IS_FTLC     := $(findstring ftlc,$(notdir $(FLY_CC)))

ifeq ($(IS_FTLC),ftlc)
BUILD_DIR   ?= $(SOURCE_ROOT)/build/ftlc
FLY_CFLAGS  ?= -std=c23 -O3
else
BUILD_DIR   ?= $(SOURCE_ROOT)/build
FLY_CFLAGS  ?= -std=c23 -O2 -Wall -Wextra -Wpedantic -Werror -DFLY_HAVE_HOT_RELOAD=1
ifeq ($(shell uname -s),Linux)
FLY_CFLAGS  += -D_DEFAULT_SOURCE
endif
endif

FLY_BIN     ?= $(BUILD_DIR)/fly
GEN_BIN     := $(BUILD_DIR)/gen_manifest
GEN_DOCS_BIN := $(BUILD_DIR)/gen_docs
DOCS_HDR    := $(BUILD_DIR)/fly_docs_gen.h
DOCS_FILES  := docs/commands.md docs/config.md docs/remote.md docs/design.md SPEC.md GUI_SPEC.md bench/README.md include/fly/api.h
TARGET      := $(shell uname -s | tr '[:upper:]' '[:lower:]')-$(shell uname -m)

MBEDTLS_DIR      := $(SOURCE_ROOT)/vendor/mbedtls
MBEDTLS_SRCS     := $(wildcard $(MBEDTLS_DIR)/library/*.c)
MBEDTLS_OBJ_DIR  := $(BUILD_DIR)/mbedtls_obj
MBEDTLS_OBJS     := $(patsubst $(MBEDTLS_DIR)/library/%.c,$(MBEDTLS_OBJ_DIR)/%.o,$(MBEDTLS_SRCS))
MBEDTLS_LIB      := $(BUILD_DIR)/libmbedtls.a
MBEDTLS_INCS     := -I"$(MBEDTLS_DIR)/include" -I"$(SOURCE_ROOT)/src/ai" -DMBEDTLS_USER_CONFIG_FILE=\"fly_mbedtls_user_config.h\"
MBEDTLS_CFLAGS   ?= -std=c99 -O2 -w $(MBEDTLS_INCS)

SQLITE_DIR       := $(SOURCE_ROOT)/vendor/sqlite
SQLITE_SRC       := $(SQLITE_DIR)/sqlite3.c
SQLITE_OBJ       := $(BUILD_DIR)/sqlite3.o
SQLITE_DEFS      := -DSQLITE_ENABLE_FTS5 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION
SQLITE_INCS      := -I"$(SQLITE_DIR)" $(SQLITE_DEFS)
SQLITE_CFLAGS    ?= -std=c99 -O2 -w $(SQLITE_DEFS)

LIB_SRCS := \
	src/base/status.c \
	src/base/arena.c \
	src/base/str.c \
	src/base/map.c \
	src/base/cancel.c \
	src/base/id.c \
	src/base/log.c \
	src/base/trace.c \
	src/base/json.c \
	src/base/schema.c \
	src/base/toml.c \
	src/base/csv.c \
	src/ai/types.c \
	src/agent/queue.c \
	src/agent/tool_batch.c \
	src/agent/loop.c

SESSION_SRCS := \
	src/session/prompt.c \
	src/session/compaction.c

STORE_SRC := src/session/store_sqlite.c
STORE_OBJ := $(BUILD_DIR)/store_sqlite.o

TOOL_HELPERS := \
	src/modules/tools/truncate.c \
	src/modules/tools/compact.c \
	src/core/allow.c \
	src/modules/tools/mutation_queue.c

EXT_CORE_SRCS := \
	src/modules/tools/guardrails.c \
	src/modules/ext/lsp_client.c

AI_NET_SRCS := \
	src/ai/sse.c \
	src/ai/http.c \
	src/ai/auth.c

TLS_SRC := src/ai/tls_mbedtls.c
TLS_OBJ := $(BUILD_DIR)/tls_mbedtls.o

MODE_SRCS := \
	src/modes/event_json.c \
	src/modes/runtime.c \
	src/modes/print.c \
	src/modes/json.c \
	src/modes/rpc.c

CORE_SRCS := \
	$(LIB_SRCS) \
	$(AI_NET_SRCS) \
	$(SESSION_SRCS) \
	$(TOOL_HELPERS) \
	$(EXT_CORE_SRCS) \
	$(MODE_SRCS) \
	src/core/docs.c \
	src/core/api_host.c \
	src/core/registry.c \
	src/core/rebuild.c \
	src/core/hot_reload.c \
	src/core/checkpoint.c \
	src/core/worktree.c \
	src/core/repomap.c \
	src/core/cli.c \
	src/main.c

FLY_LDFLAGS ?= -pthread -lm

.PHONY: all build-only manifest docs-hdr mbedtls sqlite script-lib script-test san tsan test test-m1 test-m2 test-m3 test-m4 test-m5 bench-bin bench gui-deps gui gui-test gui-bench app clean

all: build-only

$(BUILD_DIR):
	@mkdir -p "$(BUILD_DIR)"

$(GEN_BIN): tools/gen_manifest.c | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) tools/gen_manifest.c -o "$(GEN_BIN)"

$(GEN_DOCS_BIN): tools/gen_docs.c | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) tools/gen_docs.c -o "$(GEN_DOCS_BIN)"

$(DOCS_HDR): $(GEN_DOCS_BIN) $(DOCS_FILES)
	"$(GEN_DOCS_BIN)" --source-root "$(SOURCE_ROOT)" --out "$(DOCS_HDR)" $(DOCS_FILES)

docs-hdr: $(DOCS_HDR)

manifest: $(GEN_BIN) $(MANIFEST) $(DOCS_HDR)
	"$(GEN_BIN)" \
		--source-root "$(SOURCE_ROOT)" \
		--manifest "$(MANIFEST)" \
		--out-dir "$(BUILD_DIR)" \
		--compiler "$(FLY_CC)" \
		--flags "$(FLY_CFLAGS)" \
		--target "$(TARGET)"

$(MBEDTLS_OBJ_DIR):
	@mkdir -p "$(MBEDTLS_OBJ_DIR)"

$(MBEDTLS_OBJ_DIR)/%.o: $(MBEDTLS_DIR)/library/%.c src/ai/fly_mbedtls_user_config.h | $(MBEDTLS_OBJ_DIR)
	@$(FLY_CC) $(MBEDTLS_CFLAGS) -c "$<" -o "$@"

$(MBEDTLS_LIB): $(MBEDTLS_OBJS)
	@rm -f "$(MBEDTLS_LIB)"
	@ar rcs "$(MBEDTLS_LIB)" $(MBEDTLS_OBJS)

$(TLS_OBJ): $(TLS_SRC) include/fly/tls.h src/ai/fly_mbedtls_user_config.h | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" -I"$(MBEDTLS_DIR)/include" -I"$(SOURCE_ROOT)/src/ai" -DMBEDTLS_USER_CONFIG_FILE=\"fly_mbedtls_user_config.h\" -c "$(TLS_SRC)" -o "$(TLS_OBJ)"

$(SQLITE_OBJ): $(SQLITE_DIR)/sqlite3.c $(SQLITE_DIR)/sqlite3.h | $(BUILD_DIR)
	@$(FLY_CC) $(SQLITE_CFLAGS) -c "$(SQLITE_DIR)/sqlite3.c" -o "$(SQLITE_OBJ)"

$(STORE_OBJ): $(STORE_SRC) include/fly/store.h | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" -I"$(SQLITE_DIR)" -c "$(STORE_SRC)" -o "$(STORE_OBJ)"

sqlite: $(SQLITE_OBJ) $(STORE_OBJ)

mbedtls: $(MBEDTLS_LIB) $(TLS_OBJ)

ifeq ($(IS_FTLC),ftlc)
# FTLC single-process whole-program mode: compile all C sources together (no .o/.a archive step).
build-only: manifest
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" -I"$(BUILD_DIR)" $(MBEDTLS_INCS) $(SQLITE_INCS) \
		$(CORE_SRCS) $$(cat "$(BUILD_DIR)/fly_module_sources.list") \
		$(TLS_SRC) $(MBEDTLS_SRCS) $(STORE_SRC) $(SQLITE_SRC) \
		$(FLY_LDFLAGS) -o "$(FLY_BIN)"

test-m1: | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(LIB_SRCS) tests/test_m1.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m1"
	"$(BUILD_DIR)/test_m1"

test-m2: | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(MBEDTLS_INCS) $(LIB_SRCS) $(AI_NET_SRCS) \
		src/modules/providers/anthropic.c src/modules/providers/openai_compat.c src/modules/providers/openai_responses.c \
		$(TLS_SRC) $(MBEDTLS_SRCS) tests/test_m2.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m2"
	"$(BUILD_DIR)/test_m2"

test-m3: | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(SQLITE_INCS) $(LIB_SRCS) $(SESSION_SRCS) $(TOOL_HELPERS) \
		src/modules/tools/read.c src/modules/tools/bash.c src/modules/tools/script.c src/modules/tools/edit.c src/modules/tools/write.c src/modules/tools/guardrails.c \
		$(STORE_SRC) $(SQLITE_SRC) tests/test_m3.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m3"
	"$(BUILD_DIR)/test_m3"

bench-bin: | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" \
		src/base/status.c src/base/arena.c src/base/str.c src/base/json.c src/base/schema.c src/base/id.c src/ai/sse.c \
		bench/bench_core.c -lm -o "$(BUILD_DIR)/bench_core"
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(SQLITE_INCS) $(LIB_SRCS) $(SESSION_SRCS) $(TOOL_HELPERS) \
		src/modules/tools/read.c src/modules/tools/bash.c src/modules/tools/script.c src/modules/tools/edit.c src/modules/tools/write.c src/modules/tools/guardrails.c \
		$(STORE_SRC) $(SQLITE_SRC) bench/bench_m3.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/bench_m3"
else
build-only: manifest mbedtls sqlite script-lib
	$(FLY_CC) $(FLY_CFLAGS) -DFLY_HAVE_MINIZ=1 -DFLY_HAVE_SCRIPT_LIBS=1 -I"$(SOURCE_ROOT)/include" -I"$(BUILD_DIR)" -I"$(SOURCE_ROOT)/vendor/miniz" -I"$(SOURCE_ROOT)/vendor/pcre2/src" -I"$(SOURCE_ROOT)/vendor/lexbor/source" -I"$(SOURCE_ROOT)/vendor/yxml" -I"$(SOURCE_ROOT)/vendor/tree-sitter/include" \
		$(CORE_SRCS) $$(cat "$(BUILD_DIR)/fly_module_sources.list") \
		"$(TLS_OBJ)" "$(MBEDTLS_LIB)" "$(STORE_OBJ)" "$(SQLITE_OBJ)" "$(SCRIPT_LIB)" $(FLY_LDFLAGS) -o "$(FLY_BIN)"

test-m1: | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(LIB_SRCS) tests/test_m1.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m1"
	"$(BUILD_DIR)/test_m1"

test-m2: mbedtls | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(LIB_SRCS) $(AI_NET_SRCS) \
		src/modules/providers/anthropic.c src/modules/providers/openai_compat.c src/modules/providers/openai_responses.c \
		"$(TLS_OBJ)" "$(MBEDTLS_LIB)" tests/test_m2.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m2"
	"$(BUILD_DIR)/test_m2"

test-m3: sqlite | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(LIB_SRCS) $(SESSION_SRCS) $(TOOL_HELPERS) \
		src/modules/tools/read.c src/modules/tools/bash.c src/modules/tools/script.c src/modules/tools/edit.c src/modules/tools/write.c src/modules/tools/guardrails.c \
		"$(STORE_OBJ)" "$(SQLITE_OBJ)" tests/test_m3.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/test_m3"
	"$(BUILD_DIR)/test_m3"

bench-bin: sqlite | $(BUILD_DIR)
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" \
		src/base/status.c src/base/arena.c src/base/str.c src/base/json.c src/base/schema.c src/base/id.c src/ai/sse.c \
		bench/bench_core.c -lm -o "$(BUILD_DIR)/bench_core"
	$(FLY_CC) $(FLY_CFLAGS) -I"$(SOURCE_ROOT)/include" $(LIB_SRCS) $(SESSION_SRCS) $(TOOL_HELPERS) \
		src/modules/tools/read.c src/modules/tools/bash.c src/modules/tools/script.c src/modules/tools/edit.c src/modules/tools/write.c src/modules/tools/guardrails.c \
		"$(STORE_OBJ)" "$(SQLITE_OBJ)" bench/bench_m3.c $(FLY_LDFLAGS) -o "$(BUILD_DIR)/bench_m3"
endif

san:
	$(MAKE) BUILD_DIR="$(BUILD_DIR)/san" FLY_BIN="$(BUILD_DIR)/san/fly" \
		FLY_CFLAGS="-std=c23 -g -O1 -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined -fno-omit-frame-pointer" \
		build-only test-m1 test-m2 test-m3

tsan:
	$(MAKE) BUILD_DIR="$(BUILD_DIR)/tsan" FLY_BIN="$(BUILD_DIR)/tsan/fly" \
		FLY_CFLAGS="-std=c23 -g -O1 -Wall -Wextra -Wpedantic -Werror -fsanitize=thread -fno-omit-frame-pointer" \
		test-m1 test-m2 test-m3

test-m4: build-only
	python3 tests/test_m4.py "$(FLY_BIN)"

test-m5: build-only
	python3 tests/test_m5.py "$(FLY_BIN)"

test: build-only test-m1 test-m2 test-m3 test-m4 test-m5
	sh tests/test_m0.sh "$(FLY_BIN)" "$(GEN_BIN)" "$(BUILD_DIR)"

bench: build-only bench-bin
	python3 bench/run.py --fly "$(FLY_BIN)" --bench-core "$(BUILD_DIR)/bench_core" --bench-m3 "$(BUILD_DIR)/bench_m3"

# --- Vendored GUI target (Clay v0.14 + SDL3 SDL_GPU + HarfBuzz + FreeType, unified single binary via clang) ---
UNAME_S       := $(shell uname -s)
GUI_DEP_DIR   := $(SOURCE_ROOT)/build/gui_deps
GUI_BIN       ?= $(SOURCE_ROOT)/build/fly-gui
GUI_CC        := clang
GUI_CXX       := clang++
GUI_INCS      := -I"$(SOURCE_ROOT)/include" -I"$(BUILD_DIR)" \
                 -I"$(SOURCE_ROOT)/src/gui" -I"$(SOURCE_ROOT)/vendor/clay" \
                 -I"$(SOURCE_ROOT)/vendor/sdl3/include" \
                 -I"$(SOURCE_ROOT)/vendor/freetype/include" \
                 -I"$(SOURCE_ROOT)/vendor/harfbuzz/src" \
                 -I"$(SOURCE_ROOT)/vendor/nanosvg" \
                 -I"$(SOURCE_ROOT)/vendor/stb" \
                 -I"$(SOURCE_ROOT)/vendor/miniz" \
                 -I"$(SOURCE_ROOT)/vendor/pcre2/src" \
                 -I"$(SOURCE_ROOT)/vendor/lexbor/source" \
                 -I"$(SOURCE_ROOT)/vendor/yxml" \
                 -I"$(SOURCE_ROOT)/vendor/tree-sitter/include"
GUI_CFLAGS    := -std=c23 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers -DFLY_HAVE_GUI=1 -DFLY_HAVE_HOT_RELOAD=1 -DFLY_HAVE_MINIZ=1 -DFLY_HAVE_SCRIPT_LIBS=1 $(GUI_INCS)
GUI_SRCS      := src/gui/gui_fonts.c src/gui/gui_text.c src/gui/gui_gpu.c src/gui/gui_clay.c src/gui/gui_blocks.c src/gui/gui_viz.c src/gui/gui_widgets.c src/gui/gui_syntax.c src/gui/gui_icon.c src/gui/gui_svg.c src/gui/gui_img.c src/gui/gui_md.c src/gui/gui_export.c src/gui/gui_docx.c src/gui/gui_links.c src/gui/gui_tour.c src/gui/gui_git.c src/gui/gui_usage.c src/gui/gui_find.c src/gui/gui_drawer.c src/gui/gui_remote.c src/gui/gui_overlays.c src/gui/gui_bench.c src/gui/gui_main.c
MINIZ_OBJ     := $(BUILD_DIR)/miniz.o
GUI_FT_LIB    := $(GUI_DEP_DIR)/freetype/libfreetype.a
GUI_HB_LIB    := $(GUI_DEP_DIR)/harfbuzz/libharfbuzz.a
GUI_SDL_LIB   := $(GUI_DEP_DIR)/sdl3/libSDL3.a

ifeq ($(UNAME_S),Darwin)
GUI_MACOS_MENU_OBJ := $(BUILD_DIR)/gui_macos_menu.o
GUI_LDFLAGS   := -lc++ -lm -pthread \
                 -framework Cocoa -framework Metal -framework QuartzCore -framework IOKit \
                 -framework CoreVideo -framework CoreGraphics -framework CoreFoundation \
                 -framework CoreMedia -framework Carbon -framework ForceFeedback \
                 -framework GameController -framework CoreHaptics -framework UniformTypeIdentifiers
else
GUI_MACOS_MENU_OBJ :=
GUI_CFLAGS    += -D_DEFAULT_SOURCE
GUI_LDFLAGS   := -lstdc++ -lm -pthread -ldl -lrt
endif

$(GUI_FT_LIB):
	@mkdir -p "$(GUI_DEP_DIR)/freetype"
	cmake -S "$(SOURCE_ROOT)/vendor/freetype" -B "$(GUI_DEP_DIR)/freetype" -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DFT_DISABLE_ZLIB=ON -DFT_DISABLE_BZIP2=ON -DFT_DISABLE_PNG=ON \
		-DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON -DFT_DISABLE_HVF=ON
	cmake --build "$(GUI_DEP_DIR)/freetype" -j8

$(GUI_HB_LIB): $(GUI_FT_LIB)
	@mkdir -p "$(GUI_DEP_DIR)/harfbuzz"
	$(GUI_CXX) -std=c++17 -O2 -fno-exceptions -fno-rtti -DHAVE_FREETYPE=1 \
		-I"$(SOURCE_ROOT)/vendor/harfbuzz/src" -I"$(SOURCE_ROOT)/vendor/freetype/include" \
		-c "$(SOURCE_ROOT)/vendor/harfbuzz/src/harfbuzz.cc" -o "$(GUI_DEP_DIR)/harfbuzz/harfbuzz.o"
	@rm -f "$(GUI_HB_LIB)"
	ar rcs "$(GUI_HB_LIB)" "$(GUI_DEP_DIR)/harfbuzz/harfbuzz.o"

$(GUI_SDL_LIB):
	@mkdir -p "$(GUI_DEP_DIR)/sdl3"
	cmake -S "$(SOURCE_ROOT)/vendor/sdl3" -B "$(GUI_DEP_DIR)/sdl3" -DCMAKE_BUILD_TYPE=Release \
		-DSDL_STATIC=ON -DSDL_SHARED=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF \
		-DSDL_AUDIO=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF -DSDL_HIDAPI=OFF -DSDL_CAMERA=OFF -DSDL_SENSOR=OFF
	cmake --build "$(GUI_DEP_DIR)/sdl3" -j8

$(MINIZ_OBJ): $(SOURCE_ROOT)/vendor/miniz/miniz.c $(SOURCE_ROOT)/vendor/miniz/miniz.h | $(BUILD_DIR)
	@$(GUI_CC) -std=c99 -O2 -w -I"$(SOURCE_ROOT)/vendor/miniz" -c "$(SOURCE_ROOT)/vendor/miniz/miniz.c" -o "$(MINIZ_OBJ)"

# --- Pure-C scripting runtime archive (build/libfly_script.a) ---
SCRIPT_LIB      := $(SOURCE_ROOT)/build/libfly_script.a
SCRIPT_OBJ_DIR  := $(SOURCE_ROOT)/build/script_obj
SCRIPT_CC       := clang
SCRIPT_CFLAGS   := -std=c11 -O2 -w -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L

SCRIPT_PCRE2_SRCS := $(wildcard $(SOURCE_ROOT)/vendor/pcre2/src/pcre2_*.c)
SCRIPT_PCRE2_OBJS := $(patsubst $(SOURCE_ROOT)/vendor/pcre2/src/%.c,$(SCRIPT_OBJ_DIR)/pcre2_%.o,$(SCRIPT_PCRE2_SRCS))
SCRIPT_PCRE2_DEFS := -DHAVE_CONFIG_H -DPCRE2_CODE_UNIT_WIDTH=8 -DPCRE2_STATIC -DSUPPORT_PCRE2_8 -DSUPPORT_UNICODE -DMATCH_LIMIT=1000000 -DMATCH_LIMIT_DEPTH=10000

SCRIPT_YAML_SRCS  := $(wildcard $(SOURCE_ROOT)/vendor/libyaml/src/*.c)
SCRIPT_YAML_OBJS  := $(patsubst $(SOURCE_ROOT)/vendor/libyaml/src/%.c,$(SCRIPT_OBJ_DIR)/yaml_%.o,$(SCRIPT_YAML_SRCS))
SCRIPT_YAML_DEFS  := -DYAML_VERSION_MAJOR=0 -DYAML_VERSION_MINOR=2 -DYAML_VERSION_PATCH=7 -DYAML_VERSION_STRING=\"0.2.7\" -DYAML_DECLARE_STATIC

SCRIPT_TS_GRAMMAR_SRCS := \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/c/parser.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python/parser.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python/scanner.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript/parser.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript/scanner.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/json/parser.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml/parser.c \
	$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml/scanner.c

SCRIPT_LEXBOR_SRCS := $(shell find "$(SOURCE_ROOT)/vendor/lexbor/source/lexbor" -name '*.c' ! -path '*/windows_nt/*' | sort)
SCRIPT_LEXBOR_LIB  := $(SCRIPT_OBJ_DIR)/liblexbor.a

$(SCRIPT_OBJ_DIR):
	@mkdir -p "$(SCRIPT_OBJ_DIR)"

$(SCRIPT_OBJ_DIR)/yyjson.o: $(SOURCE_ROOT)/vendor/yyjson/yyjson.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/yyjson" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/yxml.o: $(SOURCE_ROOT)/vendor/yxml/yxml.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/yxml" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/utf8proc.o: $(SOURCE_ROOT)/vendor/utf8proc/utf8proc.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -DUTF8PROC_STATIC -I"$(SOURCE_ROOT)/vendor/utf8proc" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/mpack.o: $(SOURCE_ROOT)/vendor/mpack/mpack.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/mpack" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/monocypher.o: $(SOURCE_ROOT)/vendor/monocypher/monocypher.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/monocypher" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/zstd.o: $(SOURCE_ROOT)/vendor/zstd/zstd.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/zstd" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/fly_script_stb.o: $(SOURCE_ROOT)/src/script/fly_script_stb.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/stb" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/pcre2_%.o: $(SOURCE_ROOT)/vendor/pcre2/src/%.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) $(SCRIPT_PCRE2_DEFS) -I"$(SOURCE_ROOT)/vendor/pcre2/src" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/yaml_%.o: $(SOURCE_ROOT)/vendor/libyaml/src/%.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) $(SCRIPT_YAML_DEFS) -I"$(SOURCE_ROOT)/vendor/libyaml/include" -I"$(SOURCE_ROOT)/vendor/libyaml/src" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/ts_lib.o: $(SOURCE_ROOT)/vendor/tree-sitter/src/lib.c | $(SCRIPT_OBJ_DIR)
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/include" -I"$(SOURCE_ROOT)/vendor/tree-sitter/src" -c "$<" -o "$@"

$(SCRIPT_OBJ_DIR)/ts_grammars.stamp: $(SCRIPT_TS_GRAMMAR_SRCS) | $(SCRIPT_OBJ_DIR)
	@mkdir -p "$(SCRIPT_OBJ_DIR)/ts_g"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/c" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/c/parser.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/c_parser.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python/parser.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/py_parser.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/python/scanner.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/py_scanner.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript/parser.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/js_parser.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/javascript/scanner.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/js_scanner.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/json" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/json/parser.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/json_parser.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml/parser.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/toml_parser.o"
	@$(SCRIPT_CC) $(SCRIPT_CFLAGS) -I"$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml" -c "$(SOURCE_ROOT)/vendor/tree-sitter/grammars/toml/scanner.c" -o "$(SCRIPT_OBJ_DIR)/ts_g/toml_scanner.o"
	@touch "$@"

$(SCRIPT_OBJ_DIR)/lexbor.stamp: | $(SCRIPT_OBJ_DIR)
	@mkdir -p "$(SCRIPT_OBJ_DIR)/lxb"
	@for f in $(SCRIPT_LEXBOR_SRCS); do \
		o="$(SCRIPT_OBJ_DIR)/lxb/$$(echo "$$f" | sed "s|.*/vendor/lexbor/source/lexbor/||;s|/|_|g;s|\.c$$|.o|")"; \
		$(SCRIPT_CC) $(SCRIPT_CFLAGS) -DLEXBOR_STATIC -I"$(SOURCE_ROOT)/vendor/lexbor/source" -c "$$f" -o "$$o" || exit 1; \
	done
	@touch "$@"

$(SCRIPT_OBJ_DIR)/fly_base_bundle.stamp: src/base/status.c src/base/arena.c src/base/str.c src/base/json.c src/base/toml.c src/base/csv.c | $(SCRIPT_OBJ_DIR)
	@mkdir -p "$(SCRIPT_OBJ_DIR)/fly_b"
	@for f in status arena str json toml csv; do \
		$(SCRIPT_CC) -std=c23 -O2 -I"$(SOURCE_ROOT)/include" -c "$(SOURCE_ROOT)/src/base/$$f.c" -o "$(SCRIPT_OBJ_DIR)/fly_b/$$f.o" || exit 1; \
	done
	@touch "$@"

SCRIPT_CORE_OBJS := \
	$(SCRIPT_OBJ_DIR)/yyjson.o \
	$(SCRIPT_OBJ_DIR)/yxml.o \
	$(SCRIPT_OBJ_DIR)/utf8proc.o \
	$(SCRIPT_OBJ_DIR)/mpack.o \
	$(SCRIPT_OBJ_DIR)/monocypher.o \
	$(SCRIPT_OBJ_DIR)/zstd.o \
	$(SCRIPT_OBJ_DIR)/fly_script_stb.o \
	$(SCRIPT_OBJ_DIR)/ts_lib.o \
	$(SCRIPT_PCRE2_OBJS) \
	$(SCRIPT_YAML_OBJS)

$(SCRIPT_LIB): $(MINIZ_OBJ) $(SCRIPT_CORE_OBJS) $(SCRIPT_OBJ_DIR)/ts_grammars.stamp $(SCRIPT_OBJ_DIR)/lexbor.stamp $(SCRIPT_OBJ_DIR)/fly_base_bundle.stamp
	@rm -f "$(SCRIPT_LIB)"
	@ar rcs "$(SCRIPT_LIB)" $(MINIZ_OBJ) $(SCRIPT_CORE_OBJS) $(SCRIPT_OBJ_DIR)/ts_g/*.o $(SCRIPT_OBJ_DIR)/lxb/*.o $(SCRIPT_OBJ_DIR)/fly_b/*.o
	@echo "Built $(SCRIPT_LIB)"

script-lib: $(SCRIPT_LIB)

script-test: $(SCRIPT_LIB) build-only
	"$(FLY_BIN)" script tests/test_script_libs.c

gui-deps: $(GUI_FT_LIB) $(GUI_HB_LIB) $(GUI_SDL_LIB) $(MINIZ_OBJ)

GUI_OBJ_DIR   := $(BUILD_DIR)/gui_obj
GUI_MOD_SRCS  := $(shell awk 'NF==2 && substr($$1,1,1) != "\043" {print $$2}' "$(MANIFEST)")
GUI_ALL_SRCS  := $(CORE_SRCS) $(GUI_MOD_SRCS) $(GUI_SRCS)
GUI_OBJS      := $(patsubst %.c,$(GUI_OBJ_DIR)/%.o,$(GUI_ALL_SRCS))
GUI_DEPS      := $(GUI_OBJS:.o=.d)

-include $(GUI_DEPS)

$(GUI_OBJ_DIR)/src/core/docs.o: $(DOCS_HDR)
$(GUI_OBJ_DIR)/src/core/registry.o: | manifest

$(GUI_OBJ_DIR)/%.o: %.c | $(BUILD_DIR)
	@mkdir -p "$(dir $@)"
	$(GUI_CC) $(GUI_CFLAGS) -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR)/gui_macos_menu.o: src/gui/gui_macos_menu.m src/gui/gui_macos_menu.h | $(BUILD_DIR)
	$(GUI_CC) -fobjc-arc -O2 -Wall -Wextra -Werror -I"$(SOURCE_ROOT)/src/gui" -c "src/gui/gui_macos_menu.m" -o "$(BUILD_DIR)/gui_macos_menu.o"

$(GUI_BIN): mbedtls sqlite gui-deps $(SCRIPT_LIB) $(GUI_OBJS) $(GUI_MACOS_MENU_OBJ)
	$(GUI_CC) $(GUI_OBJS) $(GUI_MACOS_MENU_OBJ) \
		"$(TLS_OBJ)" "$(MBEDTLS_LIB)" "$(STORE_OBJ)" "$(SQLITE_OBJ)" "$(SCRIPT_LIB)" \
		"$(GUI_SDL_LIB)" "$(GUI_HB_LIB)" "$(GUI_FT_LIB)" $(GUI_LDFLAGS) -o "$(GUI_BIN)"

# GUI is clang-only (SDL, HarfBuzz, ObjC). Keep it on build/ even when FLY_CC=ftlc.
GUI_BUILD_DIR := $(SOURCE_ROOT)/build
ifneq ($(BUILD_DIR),$(GUI_BUILD_DIR))
gui gui-test gui-bench:
	$(MAKE) FLY_CC=clang BUILD_DIR="$(GUI_BUILD_DIR)" $@
else
gui: manifest $(GUI_BIN)

gui-test: gui
	"$(GUI_BIN)" --gui-self-test

gui-bench: gui
	"$(GUI_BIN)" --gui-bench
endif

APP_BUNDLE := $(SOURCE_ROOT)/build/fly.app
ICONSET    := $(SOURCE_ROOT)/build/fly.iconset
ICON_PPM   := $(SOURCE_ROOT)/build/fly_icon.ppm
ICON_PNG   := $(SOURCE_ROOT)/build/fly_icon_512.png

app: gui
	@rm -rf "$(APP_BUNDLE)" "$(ICONSET)"
	@mkdir -p "$(APP_BUNDLE)/Contents/MacOS" "$(APP_BUNDLE)/Contents/Resources" "$(ICONSET)"
	@cp "$(GUI_BIN)" "$(APP_BUNDLE)/Contents/MacOS/fly"
	@chmod +x "$(APP_BUNDLE)/Contents/MacOS/fly"
	"$(GUI_BIN)" --write-icon-ppm "$(ICON_PPM)"
	@sips -s format png "$(ICON_PPM)" --out "$(ICON_PNG)" >/dev/null
	@sips -z 16 16     "$(ICON_PNG)" --out "$(ICONSET)/icon_16x16.png" >/dev/null
	@sips -z 32 32     "$(ICON_PNG)" --out "$(ICONSET)/icon_16x16@2x.png" >/dev/null
	@sips -z 32 32     "$(ICON_PNG)" --out "$(ICONSET)/icon_32x32.png" >/dev/null
	@sips -z 64 64     "$(ICON_PNG)" --out "$(ICONSET)/icon_32x32@2x.png" >/dev/null
	@sips -z 128 128   "$(ICON_PNG)" --out "$(ICONSET)/icon_128x128.png" >/dev/null
	@sips -z 256 256   "$(ICON_PNG)" --out "$(ICONSET)/icon_128x128@2x.png" >/dev/null
	@sips -z 256 256   "$(ICON_PNG)" --out "$(ICONSET)/icon_256x256.png" >/dev/null
	@sips -z 512 512   "$(ICON_PNG)" --out "$(ICONSET)/icon_256x256@2x.png" >/dev/null
	@sips -z 512 512   "$(ICON_PNG)" --out "$(ICONSET)/icon_512x512.png" >/dev/null
	@iconutil -c icns "$(ICONSET)" -o "$(APP_BUNDLE)/Contents/Resources/fly.icns"
	@printf '%s\n' \
		'<?xml version="1.0" encoding="UTF-8"?>' \
		'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
		'<plist version="1.0"><dict>' \
		'  <key>CFBundleName</key><string>fly</string>' \
		'  <key>CFBundleDisplayName</key><string>fly</string>' \
		'  <key>CFBundleExecutable</key><string>fly</string>' \
		'  <key>CFBundleIdentifier</key><string>dev.fly.app</string>' \
		'  <key>CFBundleVersion</key><string>0.1.0</string>' \
		'  <key>CFBundleShortVersionString</key><string>0.1.0</string>' \
		'  <key>CFBundlePackageType</key><string>APPL</string>' \
		'  <key>CFBundleIconFile</key><string>fly</string>' \
		'  <key>NSHighResolutionCapable</key><true/>' \
		'  <key>LSMinimumSystemVersion</key><string>15.0</string>' \
		'</dict></plist>' > "$(APP_BUNDLE)/Contents/Info.plist"
	@echo "Built $(APP_BUNDLE)"
	@mkdir -p "$(APP_BUNDLE)/Contents/Resources/script_sdk/include" "$(APP_BUNDLE)/Contents/Resources/script_sdk/build"
	@cp -R "$(SOURCE_ROOT)/include/fly" "$(APP_BUNDLE)/Contents/Resources/script_sdk/include/"
	@cp "$(SCRIPT_LIB)" "$(APP_BUNDLE)/Contents/Resources/script_sdk/build/libfly_script.a"
	@for d in yyjson yxml utf8proc mpack monocypher zstd miniz stb; do \
		mkdir -p "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/$$d"; \
		cp "$(SOURCE_ROOT)/vendor/$$d/"*.h "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/$$d/"; \
	done
	@mkdir -p "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/libyaml/include" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/pcre2/src" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/tree-sitter/include" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/lexbor/source"
	@cp "$(SOURCE_ROOT)/vendor/libyaml/include/yaml.h" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/libyaml/include/"
	@cp "$(SOURCE_ROOT)/vendor/pcre2/src/pcre2.h" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/pcre2/src/"
	@cp -R "$(SOURCE_ROOT)/vendor/tree-sitter/include/tree_sitter" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/tree-sitter/include/"
	@cp -R "$(SOURCE_ROOT)/vendor/lexbor/source/lexbor" "$(APP_BUNDLE)/Contents/Resources/script_sdk/vendor/lexbor/source/"
	@mkdir -p "$(APP_BUNDLE)/Contents/Resources/fonts"
	@cp "$(SOURCE_ROOT)/vendor/fonts/"* "$(APP_BUNDLE)/Contents/Resources/fonts/"
	@echo "Bundled script_sdk into $(APP_BUNDLE)/Contents/Resources/script_sdk"

clean:
	rm -rf "$(BUILD_DIR)"
