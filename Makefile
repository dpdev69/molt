CXX := g++
VERSION := 1.0.0
OPT_FLAGS ?= -Os
ARCH_FLAGS ?= -march=native
LTO_FLAGS ?= -flto=auto
STRIP_FLAGS ?= -s
STATIC_STDLIB ?= 0
ARCH := $(shell dpkg --print-architecture 2>/dev/null || uname -m | sed 's/x86_64/amd64/;s/aarch64/arm64/')

CXXFLAGS := -std=c++20 $(OPT_FLAGS) $(ARCH_FLAGS) $(LTO_FLAGS) -ffunction-sections -fdata-sections -fno-rtti -pthread -Wall -Wextra -Wno-unused-parameter -Iinclude
LDFLAGS := $(LTO_FLAGS) -Wl,--gc-sections $(STRIP_FLAGS) -pthread
ifeq ($(STATIC_STDLIB),1)
LDFLAGS += -static-libstdc++ -static-libgcc
endif

PREFIX ?= $(HOME)/.local
BUILD_DIR := build
OBJ_DIR := $(BUILD_DIR)/obj
TARGET := $(BUILD_DIR)/mo

SRCS := $(wildcard src/*.cpp)
OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(SRCS))

.PHONY: all clean install test bench web deb tarball

all: $(TARGET)

web: include/mole/web_assets.hpp

include/mole/web_assets.hpp: web/index.html web/styles.css web/app.js scripts/embed_web.py
	python3 scripts/embed_web.py web include/mole/web_assets.hpp

$(OBJ_DIR):
	mkdir -p $(OBJ_DIR)

$(OBJ_DIR)/%.o: src/%.cpp include/mole/web_assets.hpp | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(CXX) $(OBJS) $(LDFLAGS) -o $@

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/mo
	ln -sf mo $(DESTDIR)$(PREFIX)/bin/molt

deb: $(TARGET)
	bash scripts/build_deb.sh $(TARGET) $(VERSION) $(STATIC_STDLIB) $(ARCH)

tarball: $(TARGET)
	@stage=$$(mktemp -d); \
	trap 'rm -rf "$$stage"' EXIT; \
	pkg="molt-$(VERSION)-linux-$(ARCH)"; \
	mkdir -p "$$stage/$$pkg/completions" "$$stage/$$pkg/man"; \
	install -m755 $(TARGET) "$$stage/$$pkg/mo"; \
	ln -sf mo "$$stage/$$pkg/molt"; \
	$(TARGET) completion bash > "$$stage/$$pkg/completions/mo.bash"; \
	$(TARGET) completion zsh > "$$stage/$$pkg/completions/_mo"; \
	cp packaging/man/mo.1 "$$stage/$$pkg/man/mo.1"; \
	cp LICENSE README.md "$$stage/$$pkg/"; \
	tar -C "$$stage" -czf $(BUILD_DIR)/$$pkg.tar.gz "$$pkg"; \
	echo "Built $(BUILD_DIR)/$$pkg.tar.gz"

test: $(TARGET)
	bash tests/run_tests.sh $(TARGET)

bench: $(TARGET)
	bash tests/bench.sh $(TARGET)

clean:
	rm -rf $(BUILD_DIR)
