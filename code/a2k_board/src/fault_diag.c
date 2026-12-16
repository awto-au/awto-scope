/* What the last reset left behind: Cortex-M fault registers, RCC reset flags, fatal reason (awto-2000#285). */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/arch/cpu.h>
#include <cmsis_core.h>
#if defined(CONFIG_SHELL)
#include <zephyr/shell/shell.h>
#endif

LOG_MODULE_REGISTER(a2k_fault, LOG_LEVEL_INF);

#define RCC_CSR (*(volatile uint32_t *)0x40021024U)
#define CSR_RMVF BIT(24)
#define NOTE_MAGIC 0xFA17D1A6U

/* Survives sys_reboot: SRAM is kept and .noinit is not zeroed at boot */
struct note {
	uint32_t magic, reason, pc, lr;
	char thread[16];
};
static struct note s_note __noinit;

struct snap {
	uint32_t cfsr, hfsr, mmfar, bfar, csr;
	struct note note;
	bool note_valid;
};
static struct snap s_boot;

/* Replaces the kernel's weak handler: same reset, plus the reason and thread into s_note */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	const char *name = k_thread_name_get(k_current_get());

	s_note.reason = reason;
	s_note.pc = esf ? esf->basic.pc : 0;
	s_note.lr = esf ? esf->basic.lr : 0;
	strncpy(s_note.thread, name ? name : "?", sizeof(s_note.thread) - 1);
	s_note.thread[sizeof(s_note.thread) - 1] = '\0';
	s_note.magic = NOTE_MAGIC;
	LOG_PANIC();
	sys_reboot(SYS_REBOOT_WARM);
	CODE_UNREACHABLE;
}

/* Before the kernel starts any thread: sample, then clear so the next reset starts clean */
static int capture(void)
{
	s_boot.cfsr = SCB->CFSR;
	s_boot.hfsr = SCB->HFSR;
	s_boot.mmfar = SCB->MMFAR;
	s_boot.bfar = SCB->BFAR;
	s_boot.csr = RCC_CSR;
	s_boot.note_valid = s_note.magic == NOTE_MAGIC;
	if (s_boot.note_valid) {
		s_boot.note = s_note;
		s_boot.note.thread[sizeof(s_boot.note.thread) - 1] = '\0';
	}
	s_note.magic = 0;
	SCB->CFSR = s_boot.cfsr;
	SCB->HFSR = s_boot.hfsr;
	RCC_CSR |= CSR_RMVF;
	return 0;
}
SYS_INIT(capture, PRE_KERNEL_1, 0);

static const struct { uint8_t bit; const char *name; } csr_flags[] = {
	{ 26, "PIN" }, { 27, "POR" }, { 28, "SOFT" }, { 29, "IWDG" }, { 30, "WWDG" }, { 31, "LPWR" },
};

static void csr_str(char *out, size_t n)
{
	size_t at = 0;

	out[0] = '\0';
	for (size_t i = 0; i < ARRAY_SIZE(csr_flags); i++) {
		if (s_boot.csr & BIT(csr_flags[i].bit)) {
			at += snprintk(out + at, n - at, "%s ", csr_flags[i].name);
		}
	}
}

/* One line each, for the supervisor's boot log */
void a2k_fault_log(void)
{
	char fl[32];

	csr_str(fl, sizeof(fl));
	LOG_INF("reset flags: %s(CSR 0x%08x)", fl, s_boot.csr);
	if (s_boot.cfsr || s_boot.hfsr) {
		LOG_WRN("fault regs: CFSR 0x%08x HFSR 0x%08x MMFAR 0x%08x BFAR 0x%08x", s_boot.cfsr,
			s_boot.hfsr, s_boot.mmfar, s_boot.bfar);
	}
	if (s_boot.note_valid) {
		LOG_WRN("last fatal: reason %u thread %s pc 0x%08x lr 0x%08x", s_boot.note.reason,
			s_boot.note.thread, s_boot.note.pc, s_boot.note.lr);
	}
}

#if defined(CONFIG_SHELL)
static int cmd_fault(const struct shell *sh, size_t argc, char **argv)
{
	char fl[32];

	ARG_UNUSED(argc); ARG_UNUSED(argv);
	csr_str(fl, sizeof(fl));
	shell_print(sh, "RCC_CSR 0x%08x: %s", s_boot.csr, fl[0] ? fl : "none");
	shell_print(sh, "CFSR  0x%08x", s_boot.cfsr);
	shell_print(sh, "HFSR  0x%08x", s_boot.hfsr);
	shell_print(sh, "MMFAR 0x%08x", s_boot.mmfar);
	shell_print(sh, "BFAR  0x%08x", s_boot.bfar);
	if (s_boot.note_valid) {
		shell_print(sh, "last fatal: reason %u, thread %s, pc 0x%08x, lr 0x%08x",
			    s_boot.note.reason, s_boot.note.thread, s_boot.note.pc, s_boot.note.lr);
	} else {
		shell_print(sh, "last fatal: none recorded");
	}
	return 0;
}
SHELL_CMD_REGISTER(faultinfo, NULL, "fault status left by the last reset: CFSR HFSR MMFAR BFAR, RCC reset flags, fatal reason", cmd_fault);
#endif
