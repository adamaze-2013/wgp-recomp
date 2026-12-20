#ifndef WGP_CPU_H
#define WGP_CPU_H

#include "rom.h"

#include <stdint.h>

/* WGP has two 68000s at 16 MHz sharing a 16 KB RAM window at 0x140000. */
typedef enum { CPU_MAIN, CPU_SUB, CPU_COUNT } cpu_id;

#define CPU_CLOCK 16000000
#define CPU_FRAME_CYCLES (CPU_CLOCK / 60)

int cpu_init(const rom_image *main_rom, const rom_image *main_data, const rom_image *sub_rom);
/* Run both CPUs (interpreted by Musashi) for one 60 Hz frame, starting at vblank. */
void cpu_run_frame(void);

/* Execution modes: the Musashi interpreter only, recompiled code (Musashi for
   interrupts and the few instructions the generator leaves out), or recompiled
   code with every instruction checked against Musashi. */
enum { RECOMP_OFF, RECOMP_ON, RECOMP_VERIFY };
/* Returns -1 if no generated code was built in (run tools/codegen.py, re-run cmake). */
int cpu_set_recomp(int mode);
void cpu_print_verify_summary(void);

/* The main CPU's address space, for the video hardware (big-endian words). */
const uint8_t *cpu_main_space(void);
/* The 8 screen rotation registers written through 0x600000/0x600002. */
const uint16_t *cpu_rotate_regs(void);

/* TC0220IOC port n (0 DSW A, 1 DSW B, 2 IN0, 3 IN1, 7 IN2); all active low. */
void cpu_set_input(int port, uint8_t value);
/* ADC channel n: 0 accelerator, 1 steering, 2/3 calibration, 4 brake. */
void cpu_set_adc(int channel, uint8_t value);
/* DIP switch banks A and B as the hardware reads them (active low). */
void cpu_set_dsw(unsigned int a, unsigned int b);

/* Write executed-instruction coverage as "address count predecessor" lines into
   dir/<cpu>.txt; predecessor is the instruction that ran just before the first
   execution of address. */
int cpu_write_coverage(const char *dir);
/* Debugging: print registers whenever an instruction at pc executes (first 20 hits). */
void cpu_set_log_pc(unsigned int pc);
/* Debugging: log every read and write of the 16-bit word at addr. */
void cpu_set_watch(unsigned int addr);
/* Debugging: write size bytes of a CPU's address space starting at addr to a file. */
int cpu_dump(cpu_id id, unsigned int addr, unsigned int size, const char *path);
void cpu_print_state(void);
/* Debugging: hash of all work RAM and shared RAM, to find where two runs diverge. */
uint32_t cpu_ram_hash(void);
/* Debugging: count reads outside ROM and work RAM to find polled hardware. */
void cpu_enable_read_stats(void);
void cpu_print_read_stats(int top);

#endif
