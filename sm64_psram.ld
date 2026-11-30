/*
 * Linker fragment: PSRAM-resident .bss.
 *
 * Internal DRAM is 342 KB here; the N64 had 4 MB of RDRAM, and the PC port's
 * static buffers still assume that. .psram_bss holds the engine's big arrays
 * (framebuffers, z-buffer, audio heap, decompression heap, N64 thread stacks,
 * gfx output buffer) in the 8 MB of octal PSRAM instead.
 *
 * IDF has the plumbing for this already - the `.ext_ram.bss` pattern in
 * sections.ld - but it is gated behind
 * CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY, which the prebuilt Arduino
 * libraries are not built with. A fragment is cheaper than rebuilding the
 * whole framework for one Kconfig option.
 *
 * Include with -T *after* the framework's memory.ld and sections.ld: this uses
 * the `extern_ram_seg` region they define, and must be laid out after the
 * `.ext_ram.dummy` section that sits at that region's origin.
 *
 * Note: read-only tables are moved to flash by tools/sm64_ld.py, which renames
 * their sections to `.rodata.sm64_*`. No linker support is needed for that -
 * the linker places any orphan `.rodata.*` section into the existing
 * `.flash.rodata` output section by name. Declaring a second `.flash.rodata`
 * block here would instead create a second DROM segment, which the bootloader
 * rejects at runtime ("Image contains multiple DROM segments") rather than at
 * link time. That mistake is worth knowing about; it presents as an assert in
 * esp_mmu_map_init, far from its cause.
 */

SECTIONS
{
    .psram_bss (NOLOAD) :
    {
        . = ALIGN(16);
        /*
         * Leave a gap before our data.
         *
         * This region starts exactly where IDF's PSRAM heap starts: the heap is
         * registered over the whole external-memory window minus the flash
         * rodata reservation, and our section is laid out right after that
         * reservation. So the heap's own control structures (measured: 0xeec
         * bytes) live in the first bytes of this section's address range, and
         * the engine's explicit zero-fill would wipe them. 8 KB of slack is
         * plenty and is reclaimed from the heap at boot anyway (see
         * sm64_psram_init()).
         */
        . += 0x2000;
        __psram_bss_start = ABSOLUTE(.);
        *(.psram_bss .psram_bss.*)
        . = ALIGN(16);
        __psram_bss_end = ABSOLUTE(.);
    } > extern_ram_seg
}
