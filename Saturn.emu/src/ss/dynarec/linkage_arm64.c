/* PERFDIAG diag9 (diagnostic-only): assembles linkage_arm64.s (Yabanjin
   SH2 dynarec AArch64 linkage, GPL-2.0-or-later; see that file's header)
   through the C compiler, because enable_language(ASM) fails with this
   toolchain setup and CMake drops .s sources otherwise. The assembler's
   .include only searches the compiler's working directory (the build
   dir, Saturn.emu/build/android-arm64), hence the relative path. */
__asm__(".include \"../../src/ss/dynarec/linkage_arm64.s\"\n");
