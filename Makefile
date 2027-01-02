SDK := $(shell xcrun --show-sdk-path)
MACOS_MIN ?= 15.5
KEXT := build/OpenUSB4.kext
BIN  := $(KEXT)/Contents/MacOS/OpenUSB4

COMMON_FLAGS := \
	-arch x86_64 \
	-mmacosx-version-min=$(MACOS_MIN) \
	-isysroot $(SDK) \
	-mkernel \
	-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
	-fno-builtin -fno-common -fno-stack-protector \
	-Wall -Wextra -Wno-deprecated-declarations -Wno-inconsistent-missing-override -O2 \
	-I$(SDK)/System/Library/Frameworks/Kernel.framework/Headers \
	-I$(SDK)/System/Library/Frameworks/Kernel.framework/PrivateHeaders

CXXFLAGS := $(COMMON_FLAGS) -std=gnu++17 -fno-exceptions -fno-rtti -fno-use-cxa-atexit -fapple-kext
CFLAGS   := $(COMMON_FLAGS) -std=gnu11

LDFLAGS := \
	-arch x86_64 \
	-mmacosx-version-min=$(MACOS_MIN) \
	-isysroot $(SDK) \
	-Xlinker -kext \
	-nostdlib \
	-lkmodc++ -lkmod

.PHONY: all clean check

all: $(BIN)

build:
	mkdir -p build

build/OpenUSB4.o: OpenUSB4.cpp Phoenix.hpp PhoenixProtocol.hpp OpenUSB4.hpp Wake79.hpp USB4Regs.hpp TBReportNodes.hpp TBNetwork.hpp edge.hpp idle.hpp router.hpp | build
	clang++ $(CXXFLAGS) -MMD -MP -c OpenUSB4.cpp -o $@

build/XDomain.o: XDomain.cpp OpenUSB4.hpp Phoenix.hpp PhoenixProtocol.hpp USB4Regs.hpp TBNetwork.hpp | build
	clang++ $(CXXFLAGS) -MMD -MP -c XDomain.cpp -o $@

build/TBNetwork.o: TBNetwork.cpp TBNetwork.hpp OpenUSB4.hpp Phoenix.hpp PhoenixProtocol.hpp USB4Regs.hpp | build
	clang++ $(CXXFLAGS) -MMD -MP -c TBNetwork.cpp -o $@

build/TBReportNodes.o: TBReportNodes.cpp TBReportNodes.hpp USB4Regs.hpp | build
	clang++ $(CXXFLAGS) -MMD -MP -c TBReportNodes.cpp -o $@

build/BridgePrep.o: BridgePrep.cpp BridgePrep.hpp Phoenix.hpp USB4Regs.hpp | build
	clang++ $(CXXFLAGS) -MMD -MP -c BridgePrep.cpp -o $@

build/OpenUSB4_info.o: OpenUSB4_info.c | build
	clang $(CFLAGS) -c OpenUSB4_info.c -o $@

$(BIN): build/OpenUSB4.o build/XDomain.o build/TBNetwork.o build/TBReportNodes.o build/BridgePrep.o build/OpenUSB4_info.o Info.plist
	mkdir -p $(KEXT)/Contents/MacOS
	cp Info.plist $(KEXT)/Contents/Info.plist
	clang++ $(LDFLAGS) build/OpenUSB4.o build/XDomain.o build/TBNetwork.o build/TBReportNodes.o build/BridgePrep.o build/OpenUSB4_info.o -o $(BIN)
	codesign --force -s - $(KEXT)

check: all
	codesign --verify --strict $(KEXT)
	plutil -lint $(KEXT)/Contents/Info.plist
	file $(BIN)

clean:
	rm -rf build

-include $(wildcard build/*.d)
