target_sources(n64emu PRIVATE FILE_SET CXX_MODULES
	BASE_DIRS main
	FILES main/system.ccm
)

target_sources(n64emu PRIVATE
	main/Main.cc
	main/AppMeta.cc
	main/input.cc
	main/EmuMenuViews.cc
)

# HW rendering glue calls GLES3/EGL directly (core FBO management,
# get_proc_address for the libretro core)
# note: the imagine android toolchain does not set ANDROID
target_link_libraries(n64emu PRIVATE GLESv3 EGL)
