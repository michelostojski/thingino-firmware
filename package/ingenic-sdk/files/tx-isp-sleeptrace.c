/*
 * Where the built-in T31 image driver waits.
 *
 * The part of the driver that Ingenic ships compiled calls schedule_timeout()
 * and __udelay() directly. When the firmware build copies that object into
 * the kernel tree it renames those two references to the functions below,
 * which do the same and can log each call: how long it was asked to wait, how
 * long it took, and where it was called from.
 *
 * Off by default. tx_isp_t31.wait_trace=1 on the kernel command line, or at
 * run time /sys/module/tx_isp_t31/parameters/wait_trace.
 *
 * One wait in the compiled part goes through neither: when the video input
 * unit is started for a MIPI sensor, tx_isp_vic_start() reads the unit's
 * control register in a loop of two instructions until it reads 0, which
 * takes about 0.16 s with a GC2063 and keeps the processor busy all that
 * time. With tx_isp_t31.vic_wait_sleep=1 on the kernel command line that loop
 * is replaced at start-up by a call to tx_isp_vic_wait() below, which reads
 * the same register but sleeps between the reads. The loop is found by its
 * instructions; if they are not found exactly once, nothing is changed.
 *
 * This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 */
#include <linux/delay.h>
#include <linux/hardirq.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <asm/cacheflush.h>
#include <asm/sections.h>

static int wait_trace;
module_param(wait_trace, int, 0644);

signed long tx_isp_schedule_timeout(signed long timeout);
void tx_isp_udelay(unsigned long us);

signed long tx_isp_schedule_timeout(signed long timeout)
{
	ktime_t t0 = ktime_get();
	signed long left = schedule_timeout(timeout);

	if (wait_trace)
		printk(KERN_INFO "isp wait: schedule_timeout(%ld ticks) took %lld us, %ld left, from %pS\n",
		       timeout, ktime_to_us(ktime_sub(ktime_get(), t0)), left,
		       __builtin_return_address(0));
	return left;
}

void tx_isp_udelay(unsigned long us)
{
	__udelay(us);
	if (wait_trace && us >= 500)
		printk(KERN_INFO "isp wait: udelay(%lu) from %pS\n", us,
		       __builtin_return_address(0));
}

/*
 * The wait in tx_isp_vic_start(), MIPI case, as compiled:
 *
 *	sw   v0,416(v1)		last register written before the wait
 *	lw   v1,184(s0)		v1 = the unit's registers (s0 = its state)
 * 1:	lw   v0,0(v1)		read the control register ...
 *	bnez v0,1b		... until it reads 0
 *	nop
 *	lw   a0,272(s0)		first instruction after the wait
 *
 * The three instructions of the loop become
 *
 *	jal  tx_isp_vic_wait
 *	move a0,s0		(runs before the call: its argument)
 *	lw   v1,184(s0)		v1 again, the code that follows uses it
 *
 * The code after the loop loads every other register it uses afresh, and
 * the function saves its return address, so a call is safe at this point.
 */
static int vic_wait_sleep;
module_param(vic_wait_sleep, int, 0444);
static int vic_wait_patched;
module_param(vic_wait_patched, int, 0444);

#define VIC_REGS_OFFSET	184

void tx_isp_vic_wait(void *vic);

void tx_isp_vic_wait(void *vic)
{
	void __iomem *regs = *(void __iomem **)((char *)vic + VIC_REGS_OFFSET);
	unsigned long limit = jiffies + HZ;
	ktime_t t0 = ktime_get();
	int slept = 0;

	/* where sleeping is not allowed, and after a second: as before */
	while (readl(regs)) {
		if (in_atomic() || irqs_disabled() || time_after(jiffies, limit)) {
			cpu_relax();
			continue;
		}
		usleep_range(200, 400);
		slept++;
	}
	if (wait_trace)
		printk(KERN_INFO "isp wait: video input ready after %lld us, %d sleeps\n",
		       ktime_to_us(ktime_sub(ktime_get(), t0)), slept);
}

static int __init tx_isp_vic_wait_init(void)
{
	static const u32 loop[] = {
		0xac6201a0, 0x8e0300b8, 0x8c620000, 0x1440fffe, 0x00000000, 0x8e040110,
	};
	unsigned long here = (unsigned long)tx_isp_vic_wait;
	unsigned long from = here - (512 << 10), to = here + (512 << 10);
	u32 *p, *found = NULL;
	int n = 0;

	if (!vic_wait_sleep)
		return 0;
	if (from < (unsigned long)_stext || from > here)
		from = (unsigned long)_stext;
	if (to > (unsigned long)_etext - sizeof(loop))
		to = (unsigned long)_etext - sizeof(loop);
	for (p = (u32 *)(from & ~3UL); (unsigned long)p < to; p++) {
		if (p[0] == loop[0] && !memcmp(p, loop, sizeof(loop))) {
			found = p;
			n++;
		}
	}
	if (n != 1 || (((unsigned long)(found + 3)) ^ here) >> 28) {
		printk(KERN_WARNING "tx-isp: video input wait loop found %d times, left as it is\n", n);
		return 0;
	}
	found[2] = 0x0c000000 | ((here >> 2) & 0x03ffffff);	/* jal tx_isp_vic_wait */
	found[3] = 0x02002025;					/* move a0,s0 */
	found[4] = 0x8e0300b8;					/* lw v1,184(s0) */
	flush_icache_range((unsigned long)found, (unsigned long)(found + 6));
	vic_wait_patched = 1;
	printk(KERN_INFO "tx-isp: video input wait at %p now sleeps\n", found + 2);
	return 0;
}
late_initcall(tx_isp_vic_wait_init);
