# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors

# Builds build/<Config>/RedNavi.kext. Needs macOS + Xcode command-line tools and the
# MacKernelSDK (scripts/bootstrap.sh fetches it).
ifeq ($(DEBUG),1)
CONFIG := Debug
OPT := -O0 -g -DDEBUG
else
CONFIG := Release
OPT := -Os
endif

SDK := MacKernelSDK
# RN_OUT_SUFFIX keeps a second build (other firmware, other flags) out of build/<Config>: make RN_OUT_SUFFIX=-test ...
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
	-DAPPLE -DNeXT -mmacosx-version-min=12.0 -Wall -Icompat/include -MMD -MP
# AMD's firmware, one directory of generated headers for each die (tools/gen_*_fw_header.py, docs/INSTALL.md). A die whose headers are missing is built without its firmware, and the
# kext then only reads that card.
RN_FW_DIR ?= RedNavi
RN_FW33_DIR ?= RedNavi/navi33
# $(call FWFLAGS,DIR): RN_PSP_FW_H and so on, for the headers that exist in DIR
FWFLAGS = $(foreach p,psp smu gc dmub vcn,$(if $(wildcard $(1)/$(p)_fw.h),-DRN_$(shell echo $(p) | tr a-z A-Z)_FW_H='"$(abspath $(1))/$(p)_fw.h"'))
LDFLAGS := $(ARCH) -Xlinker -kext -nostdlib -lkmod -L$(SDK)/Library -lkmodc++ -lcc_kext \
	-Xlinker -object_path_lto -Xlinker /dev/null -mmacosx-version-min=12.0

all: $(KEXT) $(FBKEXT) $(ACCELKEXT) $(ACCEL2KEXT) $(OUT)/core_kext.o

# The headers each object was built from, as the compiler lists them. The lists written by hand below missed gc_regs.h for asic.o: a new register gave a kext with the old
# offset table in it, which read a wrong register (2026-12-27: the second SDMA engine stayed halted).
-include $(wildcard $(OUT)/*.d)

# In no kext: it keeps core.h and wait.h building against the kernel headers.
$(OUT)/core_kext.o: tests/kext/core_kext.cpp compat/include/rn/core.h compat/include/rn/wait.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Every header of the kext: gfx11.h, rn_uapi.h, the generated splash and register headers changed behind a stale object once (a new splash that never reached the build).
$(OUT)/kern_probe.o: RedNavi/kern_probe.cpp $(wildcard RedNavi/*.h compat/include/*/*.h)
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/kern_audio.o: RedNavi/kern_audio.cpp RedNavi/rn_audio.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/kern_monitor.o: RedNavi/kern_monitor.cpp RedNavi/rn_monitor.h RedNavi/rn_ddc.h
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

# The flags name the headers there are, so a header that appears or goes away needs this file to notice.
$(OUT)/fw_navi32.o: RedNavi/firmware.cpp RedNavi/firmware.h $(wildcard $(RN_FW_DIR)/*_fw.h) $(OUT)/fw.flags
	$(CXX) $(CXXFLAGS) -std=c++20 -DRN_FW_SET=kRNFirmwareNavi32 '-DRN_FW_ASIC="Navi 32"' $(call FWFLAGS,$(RN_FW_DIR)) -c $< -o $@

$(OUT)/fw_navi33.o: RedNavi/firmware.cpp RedNavi/firmware.h $(wildcard $(RN_FW33_DIR)/*_fw.h) $(OUT)/fw.flags
	$(CXX) $(CXXFLAGS) -std=c++20 -DRN_FW_SET=kRNFirmwareNavi33 '-DRN_FW_ASIC="Navi 33"' $(call FWFLAGS,$(RN_FW33_DIR)) -c $< -o $@

$(OUT)/fw.flags: FORCE
	@mkdir -p $(OUT)
	@echo '$(subst ','"'"',$(call FWFLAGS,$(RN_FW_DIR)) $(call FWFLAGS,$(RN_FW33_DIR)))' | cmp -s - $@ || echo '$(subst ','"'"',$(call FWFLAGS,$(RN_FW_DIR)) $(call FWFLAGS,$(RN_FW33_DIR)))' > $@
FORCE:

$(OUT)/asic_navi32.o: RedNavi/asic_navi32.cpp RedNavi/asic.h RedNavi/dcn_replay.h RedNavi/dcn_replay_navi32_747e_7700xt.h RedNavi/linux_info_navi32.h RedNavi/linux_info_rx7700xt.h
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

$(KEXT): $(OUT)/kern_probe.o $(OUT)/kern_audio.o $(OUT)/kern_monitor.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(OUT)/fw_navi32.o $(OUT)/fw_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o RedNavi/Info.plist.in
	@mkdir -p $(KEXT)/Contents/MacOS
	$(CXX) $(LDFLAGS) $(OUT)/kern_probe.o $(OUT)/kern_audio.o $(OUT)/kern_monitor.o $(OUT)/smu13.o $(OUT)/gfx11.o $(OUT)/edid.o $(OUT)/mode_regs.o $(OUT)/asic.o $(OUT)/asic_navi32.o $(OUT)/asic_navi33.o $(OUT)/fw_navi32.o $(OUT)/fw_navi33.o $(COMPAT_OBJ) $(OUT)/kern_info.o -o $(KEXT)/Contents/MacOS/RedNavi
	@if nm -u $(KEXT)/Contents/MacOS/RedNavi | grep -E "RedNavi|rn_|kRN|^ *_g[A-Z]" | grep -vE "_g(IO|OS)"; then echo "unresolved RedNavi symbols in the kext"; exit 1; fi
	cp RedNavi/Info.plist.in $(KEXT)/Contents/Info.plist
	$(call SIGN,$(KEXT))
	@echo "built $(KEXT)"

# The framebuffer is its own kext: IOGraphicsFamily is not in the boot kernel collection OpenCore injects into.
$(OUT)/fb_kern_fb.o: RedNaviFB/kern_fb.cpp RedNavi/rn_boot_args.h RedNavi/display_policy.h RedNavi/display_policy_io.h RedNavi/navi33_fb.h RedNavi/edid.h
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
$(OUT)/accel2_kern_accel2.o: RedNaviAccel2/kern_accel2.cpp RedNaviAccel2/accel_abi.h RedNavi/display_policy.h RedNavi/display_policy_io.h RedNavi/navi33_fb.h RedNavi/edid.h RedNaviAccel/IOGraphicsAccelerator2.h RedNaviAccel2/stubs.inc RedNavi/rn_boot_args.h $(wildcard RedNaviAccel2/*.h)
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

$(MTLBUNDLE): RedNaviMTL/plugin.m RedNaviMTL/compute.m RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vt_decoder.m $(wildcard RedNaviVideo/*.c RedNaviVideo/*.h) $(wildcard RedNaviMTL/*.h) RedNaviMTL/Info.plist
	@mkdir -p $(MTLBUNDLE)/Contents/MacOS
	clang -bundle -arch x86_64 -mmacosx-version-min=12.0 -O2 -fobjc-arc -I/opt/local/include $(MTL_AIR_CFLAGS) $(MTL_BENCH_CFLAGS) $(MTL_VIDEO_CFLAGS) -I$(RN_VULKAN_HEADERS) -IRedNaviVideo -IRedNaviMTL -framework Foundation -framework Metal -framework IOKit RedNaviMTL/plugin.m RedNaviMTL/compute.m RedNaviMTL/metallib.c RedNaviMTL/rn_air.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c RedNaviMTL/rn_vt_bridge.m -DRN_IN_MTL_PLUGIN RedNaviVideo/rn_vt_decoder.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c -framework IOSurface -lcompression -framework ImageIO -framework CoreGraphics -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o $(MTLBUNDLE)/Contents/MacOS/RedNaviMTLDriver
	cp RedNaviMTL/Info.plist $(MTLBUNDLE)/Contents/Info.plist
	xattr -cr $(MTLBUNDLE)
	$(call SIGN,$(MTLBUNDLE))
	@echo "built $(MTLBUNDLE)"

$(OUT)/rn_air_warm: tools/rn_air_warm.c RedNaviMTL/rn_air.c RedNaviMTL/rn_air.h
	@mkdir -p $(OUT)
	clang -arch x86_64 -mmacosx-version-min=12.0 -O2 -IRedNaviMTL tools/rn_air_warm.c RedNaviMTL/rn_air.c -o $@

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

mtl: $(MTLBUNDLE) $(OUT)/mtl_probe $(OUT)/rn_air_warm

# The same plug-in over metal2vulkan-runtime (RedNaviMTL/rt), under construction: compute, rendering, blits, events, textures, samplers and heaps so far. RN_M2RT is rn-m2rt/ of the translator's checkout, built with
# cargo build --release. With RN_RADV=path/to/libvulkan_radeon.dylib (our Mesa build) the bundle is complete: the Vulkan loader, the driver
# and what they need go into its vk folder; without it, name a folder that has them with RN_RT_VK.
RN_M2RT ?= build/rn-m2rt
RN_RADV ?=
RN_VKLIBS ?= /opt/local/lib/libvulkan.1.dylib /opt/local/lib/libelf.0.dylib /opt/local/lib/libzstd.1.dylib /opt/local/lib/libSPIRV-Tools.dylib
RTBUNDLE := $(OUT)/rt/RedNaviMTLDriver.bundle
# The VideoToolbox decoder on the VCN, which the plug-in registers in every Metal client, and the encoder, which it registers where that is asked for (RedNaviVideo, BSD-3-Clause).
RT_VIDEO := RedNaviVideo/rn_vt_decoder.m RedNaviVideo/rn_vt_encoder.m RedNaviVideo/rn_vt_lowlatency.m RedNaviMTL/rn_vt_bridge.m RedNaviVideo/rn_vk_video.c RedNaviVideo/rn_vk_video_encode.c RedNaviVideo/rn_vk_venc_device.c
RT_FFMPEG ?= $(wildcard $(RN_FFMPEG_DIR)/lib/libavcodec.??.dylib $(RN_FFMPEG_DIR)/lib/libavutil.??.dylib)
$(RTBUNDLE): $(RN_RADV) scripts/vk_relocate.sh RedNaviMTL/plugin.m $(wildcard RedNaviMTL/rt/*.m RedNaviMTL/rt/*.h) RedNaviMTL/Info.plist RedNavi/rn_uapi.h $(RN_M2RT)/target/release/librn_m2rt.dylib $(RN_M2RT)/include/rn_m2rt.h $(RT_VIDEO) $(wildcard RedNaviVideo/*.h) RedNaviMTL/rn_vt_bridge.h
	@mkdir -p $(RTBUNDLE)/Contents/MacOS $(RTBUNDLE)/Contents/Resources/vk
	clang -bundle -arch x86_64 -mmacosx-version-min=12.0 -O2 -Wall -fobjc-arc -I$(RN_M2RT)/include -IRedNavi -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework CoreGraphics -framework ImageIO -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
		$(MTL_VIDEO_CFLAGS) -I$(RN_VULKAN_HEADERS) -I/opt/local/include -IRedNaviVideo -IRedNaviMTL -DRN_IN_MTL_RUNTIME $(RT_VIDEO) \
		-Wl,-rpath,@loader_path/../Resources/vk RedNaviMTL/plugin.m $(wildcard RedNaviMTL/rt/*.m) $(RN_M2RT)/target/release/librn_m2rt.dylib -o $(RTBUNDLE)/Contents/MacOS/RedNaviMTLDriver
	cp RedNaviMTL/Info.plist $(RTBUNDLE)/Contents/Info.plist
	rm -f $(RTBUNDLE)/Contents/Resources/vk/*.dylib
	cp $(RN_M2RT)/target/release/librn_m2rt.dylib $(RTBUNDLE)/Contents/Resources/vk/
ifneq ($(RT_FFMPEG),)
	cp $(RT_FFMPEG) $(RTBUNDLE)/Contents/Resources/vk/
endif
ifneq ($(RN_RADV),)
	cp $(RN_VKLIBS) $(RTBUNDLE)/Contents/Resources/vk/
	cp $(RN_RADV) $(RTBUNDLE)/Contents/Resources/vk/libvulkan_radeon.dylib
endif
	xattr -cr $(RTBUNDLE)
	sh scripts/vk_relocate.sh $(RTBUNDLE)/Contents/Resources/vk
	$(call SIGN,$(RTBUNDLE))
	@echo "built $(RTBUNDLE)"
mtl-rt: $(RTBUNDLE)

# The registered encoder without the card: its VideoToolbox side, with Apple's software encoder in place of the VCN (tools/rn_vt_encode_fake.m). Not part of `make test`, since it
# uses private VideoToolbox calls. The same test runs on the card with a built plug-in, see tools/rn_vt_encode_test.m.
VENC_FAKES := $(foreach f,open_own:open_own session_create:session_create session_destroy:session_destroy get_headers:get_headers update_rate_control:update encode_frame:encode_frame \
	encode_frame_rgb:encode_frame_rgb wait_writers:wait_writers,-Drn_vk_venc_$(firstword $(subst :, ,$(f)))=fake_$(lastword $(subst :, ,$(f))))
build/vt_encode_test: tools/rn_vt_encode_test.m tools/rn_vt_encode_fake.m RedNaviVideo/rn_vt_encoder.m RedNaviVideo/rn_vt_lowlatency.m RedNaviVideo/rn_vk_video_encode.c $(wildcard RedNaviVideo/*.h)
	@mkdir -p build
	clang -arch x86_64 -mmacosx-version-min=12.0 -O1 -g -c -I$(RN_VULKAN_HEADERS) -I/opt/local/include -IRedNaviVideo RedNaviVideo/rn_vk_video_encode.c -o build/vt_encode_core.o
	clang -arch x86_64 -mmacosx-version-min=12.0 -O1 -g -Wall -Wextra -fobjc-arc -fsanitize=address,undefined $(VENC_FAKES) -I$(RN_VULKAN_HEADERS) -I/opt/local/include -IRedNaviVideo \
		-framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework IOSurface tools/rn_vt_encode_test.m tools/rn_vt_encode_fake.m \
		RedNaviVideo/rn_vt_encoder.m RedNaviVideo/rn_vt_lowlatency.m build/vt_encode_core.o -o build/vt_encode_test
vt-encode-test: build/vt_encode_test
	RN_VT_ENCODE=1 build/vt_encode_test h264 420v 1280 720 40
	RN_VT_ENCODE=1 build/vt_encode_test h264 BGRA 1280 720 40
	RN_VT_ENCODE=1 build/vt_encode_test hevc 420v 1280 720 40
	RN_VT_ENCODE=1 build/vt_encode_test h264 420v 640 480 1 life
	RN_VT_ENCODE=1 RN_VT_ENCODE_LOW_LATENCY=1 build/vt_encode_test h264 420v 4096 1714 40 lowlatency
	! RN_VT_ENCODE=1 build/vt_encode_test h264 420v 1280 720 40 lowlatency

# Both plug-ins in one bundle, chosen for each process by RedNaviMTL/rt/loader.c: what a release holds (scripts/package_release.sh). The old one (compute.m) is built here too;
# RN_OLDVK is the folder with its libraries: librn_air2spirv.dylib (rn-air2spirv, branch legacy), libLLVM.dylib and what they need, rn_icd.json, the FFmpeg pair. Both get the RADV of
# RN_RADV, so that a release has one.
RN_OLDVK ?= build/oldvk
BOTHBUNDLE := $(OUT)/both/RedNaviMTLDriver.bundle
mtl-both: $(RTBUNDLE) $(MTLBUNDLE) RedNaviMTL/rt/loader.c
	@test -f $(RN_OLDVK)/librn_air2spirv.dylib || { echo "RN_OLDVK=$(RN_OLDVK) has no librn_air2spirv.dylib"; exit 1; }
	rm -rf $(BOTHBUNDLE)
	@mkdir -p $(OUT)/both
	cp -R $(MTLBUNDLE) $(BOTHBUNDLE)
	mkdir -p $(BOTHBUNDLE)/Contents/Resources
	cp -R $(RN_OLDVK) $(BOTHBUNDLE)/Contents/Resources/vk
	mv $(BOTHBUNDLE)/Contents/MacOS/RedNaviMTLDriver $(BOTHBUNDLE)/Contents/MacOS/RedNaviMTLDriver.old
	cp -R $(RTBUNDLE) $(BOTHBUNDLE)/Contents/Resources/rt.bundle
	$(if $(RN_RADV),cp $(RN_RADV) $(BOTHBUNDLE)/Contents/Resources/vk/libvulkan_radeon.dylib)
	sh scripts/vk_relocate.sh $(BOTHBUNDLE)/Contents/Resources/vk
	clang -bundle -arch x86_64 -mmacosx-version-min=12.0 -O2 -Wall RedNaviMTL/rt/loader.c -o $(BOTHBUNDLE)/Contents/MacOS/RedNaviMTLDriver
	$(call SIGN,$(BOTHBUNDLE)/Contents/MacOS/RedNaviMTLDriver.old)
	$(call SIGN,$(BOTHBUNDLE))
	@echo "built $(BOTHBUNDLE)"

# The CoreAudio plug-in for the speakers of a DisplayPort monitor (docs/DP_AUDIO.md).
AUDIOPLUGIN := $(OUT)/RedNaviAudio.driver
AUDIO_FLAGS := -std=c++17 -O2 -Wall -Wextra -framework CoreFoundation -framework IOKit -framework CoreAudio
audio: tests/host/audio_plugin_test.cpp RedNaviAudio/plugin.cpp RedNaviAudio/clock.h RedNaviAudio/Info.plist RedNavi/rn_audio.h
	@mkdir -p $(AUDIOPLUGIN)/Contents/MacOS
	clang++ $(AUDIO_FLAGS) -DRN_FAKE tests/host/audio_plugin_test.cpp RedNaviAudio/plugin.cpp -o build/audio_plugin_test
	./build/audio_plugin_test
	clang++ $(AUDIO_FLAGS) -arch x86_64 -mmacosx-version-min=12.0 -fvisibility=hidden -bundle RedNaviAudio/plugin.cpp -o $(AUDIOPLUGIN)/Contents/MacOS/RedNaviAudio
	cp RedNaviAudio/Info.plist $(AUDIOPLUGIN)/Contents/Info.plist
	xattr -cr $(AUDIOPLUGIN)
	$(call SIGN,$(AUDIOPLUGIN))
	@echo "built $(AUDIOPLUGIN)"

clean:
	rm -rf build

# Host tests for the pure parts of the compat layer (they run on the Mac, not in the kernel).
test:
	@mkdir -p build
	clang -std=gnu11 -Wall -Wextra -Werror -IRedNaviMTL tests/host/air_abi_test.c -o build/air_abi_test
	./build/air_abi_test
	clang -std=gnu11 -Wall -Wextra -fsanitize=address,undefined -IRedNaviVideo tests/host/video_format_test.c RedNaviVideo/rn_vk_video.c -o build/video_format_test
	./build/video_format_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -Wold-style-cast -fsanitize=address,undefined -Icompat/include tests/host/core_test.cpp -pthread -o build/core_test
	./build/core_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -Wold-style-cast -fsanitize=address,undefined -Icompat/include tests/host/wait_test.cpp -pthread -o build/wait_test
	./build/wait_test
	python3 -I tests/host/core_misuse_test.py
	clang++ -std=c++17 -Wall -DRN_HOST_TEST -Icompat/include tests/host/compat_test.cpp tests/host/host_hooks.cpp \
		compat/src/rn_slab.cpp compat/src/rn_firmware.cpp compat/src/rn_reg.cpp -o build/compat_test
	./build/compat_test
	clang++ -std=c++17 -Wall tests/host/edid_test.cpp RedNavi/edid.cpp -o build/edid_test
	./build/edid_test
	clang++ -std=c++17 -Wall tests/host/mode_regs_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/mode_regs_test
	./build/mode_regs_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_fb_test.cpp -o build/navi33_fb_test
	./build/navi33_fb_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/vram_pool_test.cpp -o build/vram_pool_test
	./build/vram_pool_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/vmid_sched_test.cpp -o build/vmid_sched_test
	./build/vmid_sched_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/boost_test.cpp -o build/boost_test
	./build/boost_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/display_policy_test.cpp -o build/display_policy_test
	./build/display_policy_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviAccel2 tests/host/accel_abi_test.cpp -o build/accel_abi_test
	./build/accel_abi_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNaviAccel2 tests/host/scanout_rows_test.cpp -o build/scanout_rows_test
	./build/scanout_rows_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -Wno-gnu-include-next -DRN_HOST_TEST -Icompat/include -IRedNavi \
		tests/host/smu13_policy_test.cpp RedNavi/smu13.cpp -o build/smu13_policy_test
	./build/smu13_policy_test
	clang++ -std=c++17 -Wall -Werror -DRN_HOST_TEST -Itests/host/mock -Icompat/include -IRedNavi \
		tests/host/navi33_gfx_test.cpp RedNavi/gfx11.cpp -o build/navi33_gfx_test
	./build/navi33_gfx_test
	clang++ -std=c++17 -Wall tests/host/hdmi_mode_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/hdmi_mode_test
	./build/hdmi_mode_test
	clang++ -std=c++17 -Wall -Wextra tests/host/dp_stream_test.cpp RedNavi/mode_regs.cpp RedNavi/edid.cpp -o build/dp_stream_test
	./build/dp_stream_test
	clang++ -std=c++17 -Wall -Wextra tests/host/audio_test.cpp -o build/audio_test
	build/audio_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -Wold-style-cast -fsanitize=address,undefined -Icompat/include -IRedNavi tests/host/monitor_test.cpp -o build/monitor_test
	./build/monitor_test
	clang++ -std=c++17 -Wall tests/host/asic_test.cpp RedNavi/asic.cpp RedNavi/asic_navi32.cpp RedNavi/asic_navi33.cpp -o build/asic_test
	./build/asic_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/navi33_dcn321_test.cpp -o build/navi33_dcn321_test
	./build/navi33_dcn321_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/boot_args_test.cpp -o build/boot_args_test
	./build/boot_args_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/scanout_layout_test.cpp -o build/scanout_layout_test
	./build/scanout_layout_test
	python3 -I -B tests/host/dual_train_extract.py build/stage_body.inc present scannedSurface flipLatched leaseStaged commitStaged presentStaged recordSurfHead lookupSurfHead isKnownSurfHead
	clang++ -std=c++17 -O1 -Wall -Wextra -Werror -IRedNavi -Ibuild tests/host/stage_test.cpp -o build/stage_test
	./build/stage_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/progress_test.cpp -o build/progress_test
	./build/progress_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/fan_test.cpp -o build/fan_test
	./build/fan_test
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined -IRedNavi tests/host/display_log_test.cpp -o build/display_log_test
	./build/display_log_test
	python3 -I tests/host/boot_args_doc_test.py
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
	python3 -I tests/host/compare_discovery_test.py
	python3 -I tests/host/decode_discovery_test.py
	clang++ -std=c++17 -Wall -Wextra -Werror -pedantic -IRedNavi tests/host/dual_state_test.cpp -o build/dual_state_test
	./build/dual_state_test
	python3 -I -B tests/host/dual_train_extract.py build/dual_train_body.inc
	python3 -I -B tests/host/dual_train_extract.py build/dp_program_body.inc dpProgram
	clang++ -std=c++17 -O1 -Wall -Wextra -Werror -IRedNavi -Icompat/include -Ibuild tests/host/dual_train_test.cpp RedNavi/edid.cpp -o build/dual_train_test
	./build/dual_train_test
	python3 -I -B tests/host/dual_train_extract.py build/dual_boot_body.inc dualChoose dualBoot dualEarly dpModeIndex dpTries dpFirstSetRate
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi -Ibuild tests/host/dual_boot_test.cpp RedNavi/edid.cpp -o build/dual_boot_test
	./build/dual_boot_test
	python3 -I -B tests/host/dual_train_extract.py build/hdmi_program_body.inc hdmiProgram
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi -Ibuild tests/host/hdmi_program_test.cpp RedNavi/mode_regs.cpp -o build/hdmi_program_test
	./build/hdmi_program_test
	python3 -I -B tests/host/dual_train_extract.py build/hdmi_inherit_body.inc hdmiInherit
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi -Ibuild tests/host/hdmi_inherit_test.cpp RedNavi/edid.cpp RedNavi/mode_regs.cpp -o build/hdmi_inherit_test
	./build/hdmi_inherit_test
	clang++ -std=c++17 -O1 -Wall -Wextra -Werror -IRedNavi tests/host/hdmi_rates_test.cpp RedNavi/mode_regs.cpp -o build/hdmi_rates_test
	./build/hdmi_rates_test
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi tests/host/dual_modes_test.cpp RedNavi/mode_regs.cpp -o build/dual_modes_test
	./build/dual_modes_test
	python3 -I -B tests/host/desktop_extract.py build/desktop_body.inc build/desktop_fb.inc build/desktop_members.inc
	clang++ -std=c++17 -Wall -Wextra -Werror -IRedNavi -Ibuild tests/host/desktop_test.cpp -o build/desktop_test
	./build/desktop_test

.PHONY: all clean test mtl mtl-rt mtl-both audio FORCE
