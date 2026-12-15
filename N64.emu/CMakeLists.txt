cmake_minimum_required(VERSION 4.1)

project(
	N64.emu
	DESCRIPTION "N64 emulator using Mupen64Plus-Next"
	HOMEPAGE_URL "https://www.explusalpha.com/"
)

include(emuFrameworkUtils.cmake)
printConfigInfo()
configureAppTarget(n64emu)
addPkgConfigDepMultiConfig(n64emu emuframework)
addCxxModules(n64emu emuex imagine)
evalPkgConfigFlags(n64emu all)
add_subdirectory(src)
