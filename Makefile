BUILD  ?= build
PREFIX ?= /usr
 
.PHONY: all setup build install clean
 
all: build
 
# Configure (reconfigure if the build dir already exists)
setup:
	meson setup $(BUILD) --prefix=$(PREFIX) $(if $(wildcard $(BUILD)/build.ninja),--reconfigure)
 
build: setup
	meson compile -C $(BUILD)
 
install: build
	sudo meson install -C $(BUILD)
 
clean:
	rm -rf $(BUILD)