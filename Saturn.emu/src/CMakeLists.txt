target_sources(saturnemu PRIVATE FILE_SET CXX_MODULES
	BASE_DIRS main
	FILES main/system.ccm
)

target_sources(saturnemu PRIVATE
	main/Main.cc
	main/AppMeta.cc
	main/options.cc
	main/input.cc
	main/EmuMenuViews.cc
	ss/ak93c45.cpp
	ss/cdb.cpp
	ss/scu_dsp_gen.cpp
	ss/scu_dsp_misc.cpp
	ss/smpc.cpp
	ss/ss.cpp
	ss/stvio.cpp
	ss/vdp1_line.cpp
	ss/vdp1_sprite.cpp
	ss/vdp2_render.cpp
	ss/cart.cpp
	ss/db.cpp
	ss/scu_dsp_jmp.cpp
	ss/scu_dsp_mvi.cpp
	ss/sound.cpp
	ss/vdp1.cpp
	ss/vdp1_poly.cpp
	ss/vdp2.cpp
	ss/cart/ar4mp.cpp
	ss/cart/backup.cpp
	ss/cart/cs1ram.cpp
	ss/cart/bootrom.cpp
	ss/cart/extram.cpp
	ss/cart/rom.cpp
	ss/cart/stv.cpp
	ss/input/3dpad.cpp
	ss/input/gamepad.cpp
	ss/input/gun.cpp
	ss/input/jpkeyboard.cpp
	ss/input/keyboard.cpp
	ss/input/mission.cpp
	ss/input/mouse.cpp
	ss/input/multitap.cpp
	ss/input/wheel.cpp
)
# PERFDIAG diag9 (diagnostic-only): SH2 dynarec spike, arm64 only.
# The C source includes assem_arm64.c; linkage_arm64.s provides the
# slice entry/exit and the 16 MB code buffer + memory_map in .bss.
# Hidden visibility keeps the dynarec's generic global names
# (start, source, hash_table, ...) from interposing in libmain.so.
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
	# linkage_arm64.s is assembled via linkage_arm64.c (.include):
	# enable_language(ASM) fails with this toolchain setup and CMake
	# drops .s sources otherwise.
	target_sources(saturnemu PRIVATE
		ss/dynarec/sh2_dynarec.c
		ss/dynarec/linkage_arm64.c
	)
	set_source_files_properties(ss/dynarec/linkage_arm64.c PROPERTIES
		COMPILE_OPTIONS "-fvisibility=hidden;-I${CMAKE_CURRENT_SOURCE_DIR}/ss/dynarec"
		OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ss/dynarec/linkage_arm64.s)
	set_source_files_properties(ss/dynarec/sh2_dynarec.c PROPERTIES
		COMPILE_OPTIONS "-fvisibility=hidden;-Wno-unused-function;-Wno-unused-variable;-Wno-unused-but-set-variable;-fno-sanitize=address,undefined")
endif()
