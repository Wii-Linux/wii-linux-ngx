// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Find out how long a clock switch really took, from the RTC.
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 *
 * The timebase is stopped while the system clock is switched, so all we have
 * is MINI's estimate of how long that was.  The RTC has its own crystal, but
 * only counts whole seconds, which is no use for a switch that takes a
 * fraction of one.  What is useful is the instant at which the count goes up,
 * since it repeats every second regardless of what the system clock does.  If
 * our clock loses time over a switch, that instant moves by the same amount
 * in our clock, modulo a second, and MINI's estimate being far closer than
 * half a second makes that unambiguous.
 */

#define pr_fmt(fmt)	"wii-pm: " fmt

#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/rtc.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <asm/time.h>

#include "wii-rtcphase.h"

#ifdef CONFIG_RTC_CLASS

#ifdef CONFIG_RTC_HCTOSYS_DEVICE
#define PHASE_RTC	CONFIG_RTC_HCTOSYS_DEVICE
#else
#define PHASE_RTC	"rtc0"
#endif

/* how far apart the RTC's crystal and the SoC's clock can be, in ppm */
#define PHASE_PPM_BOUND		500
/* the least that we want to be off by, when looking for an edge */
#define PHASE_MIN_TOL_NS	(100 * NSEC_PER_USEC)
/* how often to look while it isn't known where the edge is, and how roughly that is worth */
#define PHASE_COARSE_US		8000
#define PHASE_COARSE_TOL_NS	(20 * NSEC_PER_MSEC)
/* how far off MINI's estimate can be, for where to look afterwards */
#define PHASE_AFTER_TOL_NS	(250 * NSEC_PER_MSEC)
/* waking up from a long sleep is late by this much at worst */
#define PHASE_SLEEP_SLACK_NS	(20 * NSEC_PER_MSEC)
/*
 * The phase is taken to be where it was at the last measurement, give or take
 * the drift, for as long as that leaves it this sure.  Beyond that the switch
 * isn't checked, and the phase is measured again in the background.
 */
#define PHASE_MAX_UNC_NS	(6 * NSEC_PER_MSEC)
/* how far it can be off, per second since, without and with a measured drift */
#define PHASE_EXTRAP_PPM	100
#define PHASE_EXTRAP_CAL_PPM	10
/* how long to measure the drift over */
#define PHASE_CAL_MS		30000
/*
 * Measuring costs CPU time, which a governor takes for a reason to switch again,
 * so it waits for things to be quiet.  Otherwise it would never finish anyway.
 */
#define PHASE_QUIET_JIFFIES	(5 * HZ)
/* the RTC might not be there yet */
#define PHASE_START_TRIES	10

static bool have_phase;
/* a switch is about to happen: whatever is waiting for an edge should give up */
static bool phase_abort;
static DECLARE_WAIT_QUEUE_HEAD(phase_wq);
static void phase_correct_work(struct work_struct *work);
static DECLARE_DELAYED_WORK(phase_work, phase_correct_work);
static void phase_calib_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(phase_calib_work, phase_calib_fn);
/* how much longer than a second the RTC's seconds are in our clock, once measured */
static s64 phase_drift_ns;
static bool phase_drift_known;
static int phase_start_tries;
static u64 phase_est_lost_ns;
/* when the RTC's seconds last rolled over, by ktime_get_ns(), and how sure that is */
static u64 phase_edge_ns, phase_unc_ns;
/* the same, as of just before the switch */
static u64 phase_before_ns, phase_unc_before;

static int phase_secs(struct rtc_device *rtc, time64_t *secs)
{
	struct rtc_time tm;
	int ret = rtc_read_time(rtc, &tm);

	if (!ret)
		*secs = rtc_tm_to_time64(&tm);
	return ret;
}

/*
 * Poll until the seconds go up, and say when that was, give or take
 * *@uncertainty_ns.  The edge is after the start of the last read that still
 * saw the old count, and no later than the end of the first one that saw the
 * new one.  Reading back to back is the most exact, but a CPU hog, so
 * @delay_us sleeps between reads instead.
 */
static int phase_poll(struct rtc_device *rtc, unsigned int delay_us,
		      u64 *edge_ns, u64 *uncertainty_ns)
{
	u64 prev_start, t0, t1, deadline;
	time64_t s0, s1;
	int ret;

	prev_start = ktime_get_ns();
	ret = phase_secs(rtc, &s0);
	if (ret)
		return ret;

	deadline = ktime_get_ns() + NSEC_PER_SEC + NSEC_PER_SEC / 4;
	for (;;) {
		t0 = ktime_get_ns();
		ret = phase_secs(rtc, &s1);
		t1 = ktime_get_ns();
		if (ret)
			return ret;
		if (s1 != s0) {
			*edge_ns = prev_start + (t1 - prev_start) / 2;
			*uncertainty_ns = (t1 - prev_start) / 2;
			return 0;
		}
		if (t1 > deadline)
			return -ETIMEDOUT;
		if (READ_ONCE(phase_abort))
			return -ECANCELED;
		prev_start = t0;
		if (delay_us)
			usleep_range_state(delay_us, delay_us + delay_us / 4, TASK_IDLE);
		else
			cond_resched();
	}
}

static void phase_wait_until(u64 when_ns)
{
	u64 now = ktime_get_ns();

	if (when_ns > now)
		wait_event_idle_timeout(phase_wq, READ_ONCE(phase_abort),
					nsecs_to_jiffies(when_ns - now));
}

/*
 * @pred_ns and @tol_ns say where the edge is expected, so that nothing is
 * polled until then; a miss only costs a second of polling for the next one.
 * With no idea, or a wide one, it is first found roughly, which can sleep,
 * and then exactly when it comes round again.
 */
static int phase_find_edge(struct rtc_device *rtc, u64 pred_ns, u64 tol_ns,
			   u64 *edge_ns, u64 *uncertainty_ns)
{
	int ret;

	if (pred_ns)
		phase_wait_until(pred_ns - tol_ns - PHASE_SLEEP_SLACK_NS);
	if (READ_ONCE(phase_abort))
		return -ECANCELED;

	if (!pred_ns || tol_ns > PHASE_COARSE_TOL_NS) {
		ret = phase_poll(rtc, PHASE_COARSE_US, edge_ns, uncertainty_ns);
		if (ret)
			return ret;
		phase_wait_until(*edge_ns + NSEC_PER_SEC - *uncertainty_ns -
				 PHASE_MIN_TOL_NS - PHASE_SLEEP_SLACK_NS);
		if (READ_ONCE(phase_abort))
			return -ECANCELED;
	}
	return phase_poll(rtc, 0, edge_ns, uncertainty_ns);
}

/* the first edge at or after @earliest_ns that follows from @base_ns */
static u64 phase_next_edge(u64 base_ns, u64 earliest_ns)
{
	u64 n = div_u64(earliest_ns - base_ns + NSEC_PER_SEC - 1, NSEC_PER_SEC);

	return base_ns + n * NSEC_PER_SEC;
}

/*
 * The first measurement waits for an edge, and the drift needs two of them
 * far apart, so both happen in the background, from the start.
 */
static void phase_calib_fn(struct work_struct *work)
{
	struct rtc_device *rtc = rtc_class_open(PHASE_RTC);
	u64 edge, unc, pred = 0, tol = 0, span, base = phase_edge_ns;
	s64 n;

	if (!rtc) {
		if (++phase_start_tries < PHASE_START_TRIES)
			schedule_delayed_work(&phase_calib_work, HZ);
		return;
	}

	if (base) {
		tol = PHASE_MIN_TOL_NS + div_u64((ktime_get_ns() - base) * PHASE_PPM_BOUND, 1000000);
		pred = phase_next_edge(base, ktime_get_ns() + tol + PHASE_SLEEP_SLACK_NS);
	}
	if (phase_find_edge(rtc, pred, tol, &edge, &unc)) {
		rtc_class_close(rtc);
		phase_edge_ns = 0;
		return;
	}
	rtc_class_close(rtc);

	if (base) {
		span = edge - base;
		n = div_u64(span + NSEC_PER_SEC / 2, NSEC_PER_SEC);
		phase_drift_ns = div64_s64(((s64)span - n * NSEC_PER_SEC) * NSEC_PER_SEC, (s64)span);
		phase_drift_known = true;
		pr_info("the RTC's seconds are %lld ns off per second of our clock\n", phase_drift_ns);
	} else {
		schedule_delayed_work(&phase_calib_work, msecs_to_jiffies(PHASE_CAL_MS));
	}
	phase_edge_ns = edge;
	phase_unc_ns = unc;
}

void wii_rtcphase_start(void)
{
	schedule_delayed_work(&phase_calib_work, 0);
}

void wii_rtcphase_flush(void)
{
	/* a measurement spanning a switch would be no use, and nothing waits for one */
	WRITE_ONCE(phase_abort, true);
	wake_up(&phase_wq);
	cancel_delayed_work_sync(&phase_calib_work);
	/* a correction that never ran leaves the phase from before the switch, which is now wrong */
	if (cancel_delayed_work_sync(&phase_work))
		phase_edge_ns = 0;
	WRITE_ONCE(phase_abort, false);
}

void wii_rtcphase_before(void)
{
	u64 age, unc;

	have_phase = false;
	if (!phase_edge_ns)
		return;

	age = ktime_get_ns() - phase_edge_ns;
	unc = phase_unc_ns + div_u64(age * (phase_drift_known ?
				PHASE_EXTRAP_CAL_PPM : PHASE_EXTRAP_PPM), 1000000);
	if (unc > PHASE_MAX_UNC_NS) {
		phase_edge_ns = 0;
		return;
	}

	/* no waiting for an edge, they come every second */
	phase_before_ns = phase_edge_ns + div_u64(age, NSEC_PER_SEC) * (NSEC_PER_SEC + phase_drift_ns);
	phase_unc_before = unc;
	have_phase = true;
}

static void phase_correct_work(struct work_struct *work)
{
	struct rtc_device *rtc;
	u64 edge, unc, pred;
	unsigned long flags;
	s64 err;
	u64 n;
	int ret;

	rtc = rtc_class_open(PHASE_RTC);
	if (!rtc)
		return;

	pred = phase_next_edge(phase_before_ns,
			       ktime_get_ns() + PHASE_AFTER_TOL_NS + PHASE_SLEEP_SLACK_NS);
	ret = phase_find_edge(rtc, pred, PHASE_AFTER_TOL_NS, &edge, &unc);
	if (ret) {
		rtc_class_close(rtc);
		if (ret != -ECANCELED)
			pr_warn("can't find the RTC's second edge after the switch\n");
		phase_edge_ns = 0;
		return;
	}
	rtc_class_close(rtc);

	/*
	 * Our clock was behind true time by err before this edge came round,
	 * so it appears that much earlier in our clock than where it should be.
	 */
	n = div_u64(edge - phase_before_ns + NSEC_PER_SEC / 2, NSEC_PER_SEC);
	err = (s64)phase_before_ns + (s64)n * (NSEC_PER_SEC + phase_drift_ns) - (s64)edge;

	phase_unc_ns = unc;
	unc += phase_unc_before;
	if (err > (s64)unc) {
		/* MINI is meant to lean low, so only ever make up for what is missing */
		local_irq_save(flags);
		ppc_tb_advance(err);
		local_irq_restore(flags);
		edge += err;
	} else if (err < -(s64)unc) {
		pr_warn("the clock may be ahead by %lld us after the switch, leaving it\n",
			div_s64(-err, NSEC_PER_USEC));
	}

	pr_info("clock switch: MINI estimated %llu us, RTC says %lld us more (+/- %llu us)\n",
		div_u64(phase_est_lost_ns, NSEC_PER_USEC), div_s64(err, NSEC_PER_USEC),
		div_u64(unc, NSEC_PER_USEC));
	phase_edge_ns = edge;
	/* still no drift: measure it from here */
	if (!phase_drift_known)
		schedule_delayed_work(&phase_calib_work, msecs_to_jiffies(PHASE_CAL_MS));
}

/* it takes up to a second to catch the next edge, which nothing needs to wait for */
void wii_rtcphase_correct(u64 est_lost_ns)
{
	/* measuring again would only provoke more switches, and MINI's estimate is close anyway */
	if (!have_phase)
		return;
	have_phase = false;

	phase_est_lost_ns = est_lost_ns;
	schedule_delayed_work(&phase_work, PHASE_QUIET_JIFFIES);
}

#endif /* CONFIG_RTC_CLASS */
