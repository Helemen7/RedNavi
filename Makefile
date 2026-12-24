# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Builds build/<Config>/RedNavi.kext. Needs macOS + Xcode command-line tools and the
# MacKernelSDK (scripts/bootstrap.sh fetches it).
ifeq ($(DEBUG),1)
CONFIG := Debug
OPT := -O0 -g -DDEBUG
else
CONFIG := Release
OPT := -Os -Wframe-larger-than=2048 -Werror=frame-larger-than
endif

SDK := MacKernelSDK
# RN_OUT_SUFFIX keeps a build for another die (see RN_FW_DIR below) out of build/<Config>: make RN_OUT_SUFFIX=-navi33 ...
RN_OUT_SUFFIX ?=
OUT := build/$(CONFIG)$(RN_OUT_SUFFIX)
# Every kext is signed at build time (ad hoc by default, no Team ID: an ad hoc signature is all the test machines need with SIP and AMFI relaxed), so nothing has to be signed
# again where it is installed. RN_SIGN_ID=<identity> signs with a certificate instead (an Apple Development one gives a Team ID, but changes nothing for loading here).
RN_SIGN_ID ?= -
# iCloud Drive puts Finder attributes back on files of this folder at any moment, and codesign refuses them: strip and sign again until it takes (a copy made with rsync -a has none).
SIGN = for i in 1 2 3 4 5; do xattr -cr $(1); codesign -f -s "$(RN_SIGN_ID)" --timestamp=none $(1) 2>/dev/null && break; sleep 1; done; codesign --verify $(1) || { echo "cannot sign $(1)"; exit 1; }
KEXT := $(OUT)/RedNavi.kext
FBKEXT := $(OUT)/RedNaviFB.kext
ACCELKEXT := $(OUT)/RedNaviAccel.kext
ACCEL2KEXT := $(OUT)/RedNaviAccel2.kext
CXX := clang++
ARCH := -arch x86_64
CXXFLAGS := $(ARCH) $(OPT) -std=c++17 -fno-rtti -fno-exceptions -fno-builtin -fno-common -mkernel \
	-nostdinc -isystem $(SDK)/Headers -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE \
	-DAPPLE -DNeXT -mmacosx-version-min=12.0 -Wall -Icompat/include
# Optional local firmware component (python3 tools/gen_psp_fw_header.py ... RedNavi/psp_fw.h).
# A build for another die takes its generated headers from another directory and goes to its own output directory, so the headers of the first die are never touched:
#   make RN_FW_DIR=/path/to/fw33 RN_FW_ASIC="Navi 33" RN_OUT_SUFFIX=-navi33        (docs/NAVI33_LADDER.md)
RN_FW_DIR ?= RedNavi
RN_FW_ASIC ?= Navi 32
ifneq ($(RN_FW_DIR),RedNavi)
CXXFLAGS += -DRN_PSP_FW_H='"$(abspath $(RN_FW_DIR))/psp_fw.h"' -DRN_SMU_FW_H='"$(abspath $(RN_FW_DIR))/smu_fw.h"' -DRN_GC_FW_H='"$(abspath $(RN_FW_DIR))/gc_fw.h"' -DRN_DMUB_FW_H='"$(abspath $(RN_FW_DIR))/dmub_fw.h"'
endif
CXXFLAGS += -DRN_FW_ASIC='"$(RN_FW_ASIC)"'
ifneq ($(wildcard $(RN_FW_DIR)/psp_fw.h),)
CXXFLAGS += -DRN_HAVE_PSP_FW
endif
ifneq ($(wildcard $(RN_FW_DIR)/smu_fw.h),)
CXXFLAGS += -DRN_HAVE_SMU_FW
endif
ifneq ($(wildcard $(RN_FW_DIR)/gc_fw.h),)
CXXFLAGS += -DRN_HAVE_GC_FW
endif
ifneq ($(wildcard $(RN_FW_DIR)/dmub_fw.h),)
CXXFLAGS += -DRN_HAVE_DMUB_FW
endif
LDFLAGS := $(ARCH) -Xlinker -kext -nostdlib -lkmod -L$(SDK)/Library -lkmodc++ -lcc_kext \
	-Xlinker -object_path_lto -Xlinker /dev/null -mmacosx-version-min=12.0

all: $(KEXT) $(FBKEXT) $(ACCELKEXT) $(ACCEL2KEXT)

# Every header of the kext: gfx11.h, rn_uapi.h, the generated splash and register headers changed behind a stale object once (a new splash that never reached the build).
$(OUT)/kern_probe.o: RedNavi/kern_probe.cpp $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/edid.o: RedNavi/edid.cpp RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/mode_regs.o: RedNavi/mode_regs.cpp RedNavi/mode_regs.h RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic.o: RedNavi/asic.cpp RedNavi/asic.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic_navi32.o: RedNavi/asic_navi32.cpp RedNavi/asic.h RedNavi/dcn_replay.h RedNavi/linux_info_navi32.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/asic_navi33.o: RedNavi/asic_navi33.cpp RedNavi/asic.h RedNavi/linux_info_navi33.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/gfx11.o: RedNavi/gfx11.cpp $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/smu13.o: RedNavi/smu13.cpp RedNavi/smu13.h $(wildcard compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# LinuxKPI-style compat layer (see docs/COMPAT.md). Plain objects linked into RedNavi.kext.
COMPAT_SRC := $(wildcard compat/src/*.cpp)
COMPAT_OBJ := $(patsubst compat/src/%.cpp,$(OUT)/compat_%.o,$(COMPAT_SRC))

$(OUT)/compat_%.o: compat/src/%.cpp $(wildcard compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/kern_info.o: RedNavi/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(KEXT): $(OUT)/kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o RedNavi/Info.plist.in
	@mkdir -p $(KEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/kern_probe.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o -o $(KEXT)/Contents/MacOS/RedNavi
	@if nm -u $(KEXT)/Contents/MacOS/RedNavi | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the kext"; exit 1; fi
	cp RedNavi/Info.plist.in $(KEXT)/Contents/Info.plist
	$(call SIGN,$(KEXT))
	@echo "built $(KEXT)"

# The framebuffer is its own kext: IOGraphicsFamily is not in the boot kernel collection OpenCore injects into.
$(OUT)/fb_kern_fb.o: RedNaviFB/kern_fb.cpp RedNavi/display_policy.h RedNavi/display_policy_io.h RedNavi/navi33_fb.h RedNavi/navi33_cursor.h RedNavi/navi33_dcn_vbl_irq.h RedNavi/navi33_irq_owner.h RedNavi/rn_fb_interrupts.h RedNavi/edid.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/fb_kern_info.o: RedNaviFB/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(FBKEXT): $(OUT)/fb_kern_fb.o $(OUT)/fb_kern_info.o RedNaviFB/Info.plist.in
	@mkdir -p $(FBKEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/fb_kern_fb.o $(OUT)/fb_kern_info.o -o $(FBKEXT)/Contents/MacOS/RedNaviFB
	cp RedNaviFB/Info.plist.in $(FBKEXT)/Contents/Info.plist
	$(call SIGN,$(FBKEXT))
	@echo "built $(FBKEXT)"

# The accelerator skeleton (M6): also an AuxKC kext, it depends on IOAcceleratorFamily2 (docs/M6_ACCELERATOR_STUDY.md).
$(OUT)/accel_kern_accel.o: RedNaviAccel/kern_accel.cpp
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/accel_kern_info.o: RedNaviAccel/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(ACCELKEXT): $(OUT)/accel_kern_accel.o $(OUT)/accel_kern_info.o RedNaviAccel/Info.plist.in
	@mkdir -p $(ACCELKEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/accel_kern_accel.o $(OUT)/accel_kern_info.o -o $(ACCELKEXT)/Contents/MacOS/RedNaviAccel
	cp RedNaviAccel/Info.plist.in $(ACCELKEXT)/Contents/Info.plist
	$(call SIGN,$(ACCELKEXT))
	@echo "built $(ACCELKEXT)"

# RedNaviAccel2 (M6): the same family dependency, but the family's own start() runs (docs/M6_ACCELERATOR_STUDY.md).
$(OUT)/accel2_kern_accel2.o: RedNaviAccel2/kern_accel2.cpp RedNaviAccel2/accel_abi.h RedNavi/display_policy.h RedNavi/display_policy_io.h RedNavi/navi33_fb.h RedNavi/edid.h RedNaviAccel/IOGraphicsAccelerator2.h RedNaviAccel2/stubs.inc $(wildcard RedNaviAccel2/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/accel2_kern_info.o: RedNaviAccel2/kern_info.c
	@mkdir -p $(OUT)
	clang $(ARCH) $(OPT) -mkernel -nostdinc -isystem $(SDK)/Headers -DKERNEL -mmacosx-version-min=12.0 -c $< -o $@

$(ACCEL2KEXT): $(OUT)/accel2_kern_accel2.o $(OUT)/accel2_kern_info.o RedNaviAccel2/Info.plist.in
	@mkdir -p $(ACCEL2KEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/accel2_kern_accel2.o $(OUT)/accel2_kern_info.o -o $(ACCEL2KEXT)/Contents/MacOS/RedNaviAccel2
	cp RedNaviAccel2/Info.plist.in $(ACCEL2KEXT)/Contents/Info.plist
	$(call SIGN,$(ACCEL2KEXT))
	@echo "built $(ACCEL2KEXT)"

# The Metal plug-in stub (user space, docs/M6_ACCELERATOR_STUDY.md) and the program that makes Metal load it.
MTLBUNDLE := $(OUT)/RedNaviMTLDriver.bundle
# Video decode (RedNaviVideo, darrenintr): FFmpeg's headers from scripts/build_video_ffmpeg.sh; its LGPL libraries are loaded at run time from the bundle's vk folder.
RN_FFMPEG_DIR ?= build/ffmpeg-video
RN_VULKAN_HEADERS ?= build/toolchain/vulkan-headers/include
# Optional: enable the legacy 60-byte stitching/516064e reflection adapter only
# when paired with a translator library whose Mach-O LC_UUID matches.
MTL_AIR_CFLAGS := $(if $(RN_AIR_STITCHING_UUID),-DRN_AIR_STITCHING_UUID='"$(RN_AIR_STITCHING_UUID)"')
MTL_BENCH_CFLAGS := $(if $(filter 1,$(RN_GOP_BENCH)),-DRN_GOP_BENCH)
MTL_VIDEO_CFLAGS := $(if $(wildcard $(RN_FFMPEG_DIR)/include/libavcodec/avcodec.h),-DRN_HAVE_FFMPEG_HEADERS=1 -I$(RN_FFMPEG_DIR)/include,-DRN_HAVE_FFMPEG_HEADERS=0)

$(MTLBUNDLE): RedNaviMTL/plugin.m RedNaviMTL/compute.m RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vt_decoder.m $(wildcard RedNaviVideo/*.c RedNaviVideo/*.h) $(wildcard RedNaviMTL/*.h) RedNaviMTL/Info.plist
	@mkdir -p $(MTLBUNDLE)/Contents/MacOS
	clang -bundle -arch x86_64 -mmacosx-version-min=12.0 -O2 -fobjc-arc -I/opt/local/include $(MTL_AIR_CFLAGS) $(MTL_BENCH_CFLAGS) $(MTL_VIDEO_CFLAGS) -I$(RN_VULKAN_HEADERS) -IRedNaviVideo -IRedNaviMTL -framework Foundation -framework Metal -framework IOKit RedNaviMTL/plugin.m RedNaviMTL/compute.m RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_admission.c RedNaviMTL/rn_caps.c RedNaviMTL/rn_hang.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_vt_bridge.m -DRN_IN_MTL_PLUGIN RedNaviVideo/rn_vt_decoder.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c -framework IOSurface -lcompression -framework ImageIO -framework CoreGraphics -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o $(MTLBUNDLE)/Contents/MacOS/RedNaviMTLDriver
	cp RedNaviMTL/Info.plist $(MTLBUNDLE)/Contents/Info.plist
	xattr -cr $(MTLBUNDLE)
	$(call SIGN,$(MTLBUNDLE))
	@echo "built $(MTLBUNDLE)"

$(OUT)/mtl_probe: RedNaviMTL/mtl_probe.m
	@mkdir -p $(OUT)
	clang -arch x86_64 -mmacosx-version-min=12.0 -framework Metal -framework Foundation $< -o $@

# VideoToolbox decoder plug-in (install in /Library/Video/Plug-Ins): H.264 and HEVC on the VCN for AVPlayer and the video wallpaper. It loads RADV and FFmpeg from the
# installed Metal plug-in's vk folder.
VTDECBUNDLE := $(OUT)/RedNaviVTDecoder.bundle
$(VTDECBUNDLE): RedNaviVideo/rn_vt_decoder.m RedNaviVideo/VTDecoder-Info.plist RedNaviMTL/rn_vt_bridge.m RedNaviMTL/rn_vt_bridge.h $(wildcard RedNaviVideo/*.c RedNaviVideo/*.h)
	@mkdir -p $(VTDECBUNDLE)/Contents/MacOS
	clang -bundle -arch x86_64 -mmacosx-version-min=12.0 -O2 -fobjc-arc $(MTL_VIDEO_CFLAGS) -I$(RN_VULKAN_HEADERS) -IRedNaviVideo -IRedNaviMTL RedNaviVideo/rn_vt_decoder.m RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c -framework Foundation -framework IOSurface -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o $(VTDECBUNDLE)/Contents/MacOS/RedNaviVTDecoder
	cp RedNaviVideo/VTDecoder-Info.plist $(VTDECBUNDLE)/Contents/Info.plist
	xattr -cr $(VTDECBUNDLE)
	$(call SIGN,$(VTDECBUNDLE))
	@echo "built $(VTDECBUNDLE)"

mtl: $(MTLBUNDLE) $(OUT)/mtl_probe

clean:
	rm -rf build

# Host tests for the pure parts of the compat layer (they run on the Mac, not in the kernel).
test:
	@mkdir -p build
	clang -std=gnu11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/air_abi_test.c -o build/air_abi_test
	./build/air_abi_test
	clang++ -std=c++17 -Wall -DRN_HOST_TEST -Icompat/include tests/host/compat_test.cpp tests/host/host_hooks.cpp \
		compat/src/rn_slab.cpp compat/src/rn_firmware.cpp compat/src/rn_reg.cpp -o build/compat_test
	./build/compat_test
	clang++ -std=c++17 -Wall tests/host/edid_test.cpp RedNavi/edid.cpp -o build/edid_test
	./build/edid_test
	clang++ -std=c++17 -Wall tests/host/mode_regs_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/mode_regs_test
	./build/mode_regs_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test
	./build/navi33_fb_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/display_policy_test.cpp -o build/display_policy_test
	./build/display_policy_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviAccel2 tests/host/accel_abi_test.cpp -o build/accel_abi_test
	./build/accel_abi_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -DRN_HOST_TEST -Icompat/include -IRedNavi \
		tests/host/smu13_policy_test.cpp RedNavi/smu13.cpp -o build/smu13_policy_test
	./build/smu13_policy_test
	clang++ -std=c++17 -Wall -Werror -DRN_HOST_TEST -Itests/host/mock -Icompat/include -IRedNavi \
		tests/host/navi33_gfx_test.cpp RedNavi/gfx11.cpp -o build/navi33_gfx_test
	./build/navi33_gfx_test
	clang++ -std=c++17 -Wall tests/host/hdmi_mode_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/hdmi_mode_test
	./build/hdmi_mode_test
	clang++ -std=c++17 -Wall tests/host/asic_test.cpp RedNavi/asic.cpp RedNavi/asic_navi32.cpp RedNavi/asic_navi33.cpp -o build/asic_test
	./build/asic_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_dcn321_test.cpp -o build/navi33_dcn321_test
	./build/navi33_dcn321_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_modeset_test.cpp RedNavi/edid.cpp -o build/navi33_modeset_test
	./build/navi33_modeset_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_vbios_display_test.cpp RedNavi/edid.cpp -o build/navi33_vbios_display_test
	./build/navi33_vbios_display_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_dcn_display_features_test.cpp RedNavi/edid.cpp -o build/navi33_dcn_display_features_test
	./build/navi33_dcn_display_features_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_dcn_scanout_queue_test.cpp -o build/navi33_dcn_scanout_queue_test
	./build/navi33_dcn_scanout_queue_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNaviFB tests/host/rn_fb_attr_policy_test.cpp -o build/rn_fb_attr_policy_test
	./build/rn_fb_attr_policy_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/rn_fb_interrupts_test.cpp -o build/rn_fb_interrupts_test
	./build/rn_fb_interrupts_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNaviAccel2 tests/host/scanout_rows_test.cpp -o build/scanout_rows_test
	./build/scanout_rows_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNaviAccel2 tests/host/rn_accel2_bringup_test.cpp -o build/rn_accel2_bringup_test
	./build/rn_accel2_bringup_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_gfx_cg_test.cpp -o build/navi33_gfx_cg_test
	./build/navi33_gfx_cg_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_client_teardown_test.cpp -o build/navi33_client_teardown_test
	./build/navi33_client_teardown_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/rn_gpu_client_policy_test.cpp -o build/rn_gpu_client_policy_test
	./build/rn_gpu_client_policy_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_vram_pool_test.cpp -o build/navi33_vram_pool_test
	./build/navi33_vram_pool_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/dma_pages_test.cpp -o build/dma_pages_test
	./build/dma_pages_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/rn_queue_hang_policy_test.cpp -o build/rn_queue_hang_policy_test
	./build/rn_queue_hang_policy_test
	clang -std=gnu11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/metal_hang_test.c -pthread -o build/metal_hang_test
	./build/metal_hang_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_irq_owner_policy_test.cpp -o build/navi33_irq_owner_policy_test
	./build/navi33_irq_owner_policy_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_dcn_vbl_irq_test.cpp -o build/navi33_dcn_vbl_irq_test
	./build/navi33_dcn_vbl_irq_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_irq_eop_test.cpp -o build/navi33_irq_eop_test
	./build/navi33_irq_eop_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_sdma_queue_test.cpp -o build/navi33_sdma_queue_test
	./build/navi33_sdma_queue_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_gfxoff_test.cpp -o build/navi33_gfxoff_test
	./build/navi33_gfxoff_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_smu_dpm_test.cpp -o build/navi33_smu_dpm_test
	./build/navi33_smu_dpm_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_smu_governor_test.cpp -o build/navi33_smu_governor_test
	./build/navi33_smu_governor_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_smu_od_test.cpp -o build/navi33_smu_od_test
	./build/navi33_smu_od_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_gov_activity_test.cpp -o build/navi33_gov_activity_test
	./build/navi33_gov_activity_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/navi33_pm_suspend_test.cpp -o build/navi33_pm_suspend_test
	./build/navi33_pm_suspend_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/rn_sync_order_test.cpp -o build/rn_sync_order_test
	./build/rn_sync_order_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/rn_gfx_prio_test.cpp -o build/rn_gfx_prio_test
	./build/rn_gfx_prio_test
	clang -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_admission_test.c RedNaviMTL/rn_admission.c -o build/rn_admission_test
	./build/rn_admission_test
	clang -std=c11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/rn_surface_rows_test.c -o build/rn_surface_rows_test
	./build/rn_surface_rows_test
	@if [ -f "$(RN_VULKAN_HEADERS)/vulkan/vulkan.h" ]; then \
		clang -std=c11 -Wall -Wextra -Werror -I$(RN_VULKAN_HEADERS) -IRedNaviVideo tests/host/rn_vk_video_encode_test.c RedNaviVideo/rn_vk_video_encode.c -o build/rn_vk_video_encode_test && \
		./build/rn_vk_video_encode_test && \
		clang -std=c11 -Wall -Wextra -I$(RN_VULKAN_HEADERS) -IRedNaviMTL tests/host/rn_caps_test.c -pthread -ldl -o build/rn_caps_test && \
		./build/rn_caps_test && \
		env -u RN_MTL_TILE_SHADERS ./build/rn_caps_test --interlock-only && \
		RN_MTL_TILE_SHADERS=1 ./build/rn_caps_test --interlock-only; \
	else echo "skipped rn_vk_video_encode_test/rn_caps_test (no vulkan.h at $(RN_VULKAN_HEADERS))"; fi
	python3 -I tests/host/compare_discovery_test.py
	python3 -I tests/host/decode_discovery_test.py

.PHONY: all clean test mtl
