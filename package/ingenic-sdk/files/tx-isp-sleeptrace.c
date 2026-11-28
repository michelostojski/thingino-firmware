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
 * This program is licensed "as is" without any
 * warranty of any kind, whether express or implied.
 */
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/sched.h>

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
