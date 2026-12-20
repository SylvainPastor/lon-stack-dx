# Makefile - thin wrapper around CMake to build the LON Stack DX example
# for the U61 USB dongle (Echelon/EnOcean MIP/U61 FTDI key, e.g. TP/FT-10)
# on a native Linux host (x86-64).
#
# Uses a classic "Unix Makefiles" generator by default (not Ninja). It does
# NOT use the CMake presets (which force Ninja); instead it configures CMake
# directly and overrides the cache variables that select the U61 interface
# and the serial device.
#
# Targets:
#   make           -> configure + build for the U61 dongle (default)
#   make u61       -> same as above
#   make sim       -> build the example and lon_sim_hub for the virtual
#                     LON channel (no LON hardware needed)
#   make tools     -> build the Linux development tools (lon_image_dump)
#   make clean     -> remove the CMake build tree
#   make help      -> show this help
#
# Override any variable on the command line, e.g.:
#   make u61 DEV=/dev/ttyUSB1
#   make u61 GEN=Ninja
#   make u61 PLATFORM=PLATFORM_ID_LINUX64_X86_GCC

BUILD_DIR ?= build/u61
SIM_BUILD_DIR ?= build/sim
TOOLS_BUILD_DIR ?= build/tools
GEN       ?= Unix Makefiles
TARGET    ?= lon_stack_example1

# U61 dongle configuration.
IFACE     ?= LON_USB_INTERFACE_U61   # U61 (UMIP) interface, FTDI/ttyUSB
DEV       ?= /dev/ttyUSB0            # serial device of the dongle
LDISC     ?= -1                      # -1 = userspace MIP (no kernel line discipline)

# Optional PLATFORM_ID override (leave empty to use the project default).
PLATFORM  ?=

CMAKE_DEFS := \
	-DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
	-DLON_USB_IFACE_TYPE=$(IFACE) \
	-DUSB_DEV_NAME=$(DEV) \
	-DUSB_LINE_DISCIPLINE=$(LDISC)
ifneq ($(PLATFORM),)
CMAKE_DEFS += -DPLATFORM_ID=$(PLATFORM)
endif

# Virtual LON channel configuration (LON_SIM).
SIM_CMAKE_DEFS := \
	-DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
	-DLON_SIM=ON
ifneq ($(PLATFORM),)
SIM_CMAKE_DEFS += -DPLATFORM_ID=$(PLATFORM)
endif

# Development tools (Linux).  Same stack configuration as the default build,
# so that the tools read the persistent images written by the applications.
TOOLS_CMAKE_DEFS := \
	-DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
	-DLON_STACK_BUILD_TOOLS=ON \
	-DLON_STACK_BUILD_EXAMPLE=OFF
ifneq ($(PLATFORM),)
TOOLS_CMAKE_DEFS += -DPLATFORM_ID=$(PLATFORM)
endif

.PHONY: u61 sim tools clean help
.DEFAULT_GOAL := u61

u61:
	cmake -S . -B $(BUILD_DIR) -G "$(GEN)" $(CMAKE_DEFS)
	cmake --build $(BUILD_DIR) --target $(TARGET) -j
	@echo "Built: $(BUILD_DIR)/$(TARGET)"

sim:
	cmake -S . -B $(SIM_BUILD_DIR) -G "$(GEN)" $(SIM_CMAKE_DEFS)
	cmake --build $(SIM_BUILD_DIR) --target $(TARGET) lon_sim_hub -j
	@echo "Built: $(SIM_BUILD_DIR)/$(TARGET) $(SIM_BUILD_DIR)/lon_sim_hub"

tools:
	cmake -S . -B $(TOOLS_BUILD_DIR) -G "$(GEN)" $(TOOLS_CMAKE_DEFS)
	cmake --build $(TOOLS_BUILD_DIR) --target lon_image_dump -j
	@echo "Built: $(TOOLS_BUILD_DIR)/lon_image_dump"

clean:
	rm -rf build

help:
	@echo "LON Stack DX - native build for the U61 USB dongle"
	@echo ""
	@echo "Targets:"
	@printf '  %-9s %s\n' "make"  "configure + build the example for U61 (default)"
	@printf '  %-9s %s\n' "u61"   "same as the default target"
	@printf '  %-9s %s\n' "sim"   "build the example + lon_sim_hub (virtual channel)"
	@printf '  %-9s %s\n' "tools" "build the Linux tools (lon_image_dump)"
	@printf '  %-9s %s\n' "clean" "remove the CMake build tree (build/)"
	@printf '  %-9s %s\n' "help"  "show this help"
	@echo ""
	@echo "Variables (name, default, description):"
	@printf '  %-14s %-25s %s\n' "DEV"      "/dev/ttyUSB0"          "serial device of the dongle"
	@printf '  %-14s %-25s %s\n' "IFACE"    "LON_USB_INTERFACE_U61" "U61 (UMIP) interface type"
	@printf '  %-14s %-25s %s\n' "LDISC"    "-1"                    "userspace MIP (no kernel ldisc)"
	@printf '  %-14s %-25s %s\n' "GEN"      "Unix Makefiles"        "CMake generator (e.g. Ninja)"
	@printf '  %-14s %-25s %s\n' "BUILD_DIR"     "build/u61"        "build tree of the u61 target"
	@printf '  %-14s %-25s %s\n' "SIM_BUILD_DIR" "build/sim"        "build tree of the sim target"
	@printf '  %-14s %-25s %s\n' "TOOLS_BUILD_DIR" "build/tools"    "build tree of the tools target"
	@printf '  %-14s %-25s %s\n' "PLATFORM" "(project default)"     "optional PLATFORM_ID override"
	@echo ""
	@echo "Examples:  make u61 DEV=/dev/ttyUSB1   |   make u61 GEN=Ninja"
	@echo ""
	@echo "Requires cmake (>=3.13) and make. Free /dev/ttyUSB0 (stop lonifd) first."
