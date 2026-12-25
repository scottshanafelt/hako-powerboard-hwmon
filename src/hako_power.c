// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Power calibration for the Hako-Core Powerboard's four 12 V shunts.
 *
 * Pure integer maths with no hardware access, so test/run_power_test.sh can
 * build this file in userspace and check it against HakoFoundry's results.
 */

#include <linux/math64.h>
#include <linux/types.h>

#include "hako_power.h"

/*
 * Linear calibration, scaled by 1000 to stay in integers:
 *   current_A = (raw - intercept) / slope, or 0 if raw <= 0
 *   power_W   = current_A * 12
 */
struct hako_power_cal {
	s32 intercept_x1000;
	u32 slope_x1000;
};

static const struct hako_power_cal hako_cal_2_0 = { -1375, 3574 };
static const struct hako_power_cal hako_cal_2_1 = { -1069, 3284 };
static const struct hako_power_cal hako_cal_2_4 = { 0, 925250 }; /* and later */

/*
 * HW 2.2 / 2.3 use a regression over all four shunts instead. Coefficients are
 * HakoFoundry's float values * 12 V * 1e12, so each product is in picowatts.
 */
struct hako_mv22_row {
	s64 c[11];
};

static const struct hako_mv22_row hako_mv22_coefs[HAKO_POWER_NUM_CHAN] = {
	{ { 253200000000LL, 12720000000LL, -17160000LL, -15720000LL, -14520000LL,
	    -15600LL, -17040LL, -19320LL, -1332LL, -1476LL, -1740LL } },
	{ { -267600000000LL, -14520000LL, 12720000000LL, -13320000LL, -12120000LL,
	    -14520LL, -15720LL, -17160LL, -1452LL, -1596LL, -1860LL } },
	{ { -294000000000LL, -12120000LL, -15720000LL, 12720000000LL, -10920000LL,
	    -13320LL, -14520LL, -15720LL, -1572LL, -1716LL, -1980LL } },
	{ { -337200000000LL, -9720000LL, -13320000LL, -14520000LL, 12720000000LL,
	    -12120LL, -13320LL, -14520LL, -1692LL, -1836LL, -2100LL } },
};

/*
 * HakoFoundry's MANUAL_OFFSETS: a correction in watts, looked up by the shunt
 * with the highest load and that load rounded to a multiple of 12 W.
 */
struct hako_mv22_off_entry {
	int wattage;             /* expected wattage key (multiple of 12); 0 = sentinel */
	int offset[HAKO_POWER_NUM_CHAN];
};

static const struct hako_mv22_off_entry hako_mv22_off_s1[] = {
	{ 108, { 1, 0, 0, 0 } }, { 120, { 1, 0, 0, 0 } }, { 132, { 1, 0, 0, 0 } },
	{ 144, { 13, 0, 0, 0 } }, { 156, { 13, 0, 0, 0 } }, { 168, { 1, 0, 0, 0 } },
	{ 0, { 0, 0, 0, 0 } },
};

static const struct hako_mv22_off_entry hako_mv22_off_s2[] = {
	{ 24, { 0, 1, 0, 0 } }, { 36, { 0, 1, 0, 0 } }, { 48, { 0, 1, 0, 0 } },
	{ 60, { 0, 1, 0, 0 } }, { 72, { 0, 1, -1, 0 } }, { 84, { 0, 1, -1, 0 } },
	{ 96, { 0, 1, -1, 0 } }, { 108, { 0, 1, -1, 0 } }, { 120, { 0, 1, -2, 0 } },
	{ 132, { 0, 1, -2, 0 } }, { 144, { 0, 1, -2, 0 } }, { 156, { 0, 1, -2, 0 } },
	{ 168, { 0, 1, -2, 0 } },
	{ 0, { 0, 0, 0, 0 } },
};

static const struct hako_mv22_off_entry hako_mv22_off_s3[] = {
	{ 24, { 0, 0, 1, 0 } }, { 36, { 0, 0, 1, 0 } }, { 48, { 0, 0, 1, 0 } },
	{ 60, { 0, -1, 1, 0 } }, { 72, { 0, -1, 1, 0 } }, { 84, { 0, -1, 1, 0 } },
	{ 96, { 0, -1, 1, 0 } }, { 108, { 0, -1, 1, 0 } }, { 120, { 0, -2, 1, 0 } },
	{ 132, { 0, -2, 1, 0 } }, { 144, { 0, -2, -11, 0 } }, { 156, { 0, -2, 1, 0 } },
	{ 168, { 0, -3, 1, 0 } },
	{ 0, { 0, 0, 0, 0 } },
};

static const struct hako_mv22_off_entry hako_mv22_off_s4[] = {
	{ 12, { 0, 0, 0, 1 } }, { 24, { 0, 0, 0, 1 } }, { 36, { 0, 0, 0, 1 } },
	{ 48, { 0, 0, 0, 1 } }, { 60, { 0, 0, 0, 1 } }, { 72, { 0, 0, 0, 1 } },
	{ 84, { 0, 0, 0, 1 } }, { 96, { 0, 0, 0, 1 } }, { 108, { 0, 0, 0, 1 } },
	{ 120, { 0, 0, 0, 1 } }, { 132, { 0, 0, 0, 1 } }, { 144, { 0, 0, 0, 1 } },
	{ 156, { 0, 0, 0, 1 } }, { 168, { 0, 0, 0, 1 } },
	{ 0, { 0, 0, 0, 0 } },
};

static const struct hako_mv22_off_entry * const
hako_mv22_off_tables[HAKO_POWER_NUM_CHAN] = {
	hako_mv22_off_s1, hako_mv22_off_s2, hako_mv22_off_s3, hako_mv22_off_s4,
};

/*
 * Divide, rounding to nearest with ties to even, as numpy and Python's round()
 * do. Rounding ties up picks the wrong offset row at the midpoint between two
 * 12 W steps. d must be even.
 */
static u64 hako_div_round_even(u64 n, u64 d)
{
	u64 rem;
	u64 q = div64_u64_rem(n, d, &rem);

	if (rem > d / 2 || (rem == d / 2 && (q & 1)))
		q++;
	return q;
}

static void hako_power_regression(const long raw[HAKO_POWER_NUM_CHAN],
				  long uw[HAKO_POWER_NUM_CHAN])
{
	const s64 f[] = {
		1, raw[0], raw[1], raw[2], raw[3],
		(s64)raw[0] * raw[1], (s64)raw[0] * raw[2], (s64)raw[0] * raw[3],
		(s64)raw[1] * raw[2], (s64)raw[1] * raw[3], (s64)raw[2] * raw[3],
	};
	const struct hako_mv22_off_entry *off;
	int watts[HAKO_POWER_NUM_CHAN];
	int top = 0, step, i, j;

	for (i = 0; i < HAKO_POWER_NUM_CHAN; i++) {
		s64 pw = 0;

		for (j = 0; j < 11; j++)
			pw += hako_mv22_coefs[i].c[j] * f[j];
		watts[i] = pw > 0 ? hako_div_round_even(pw, 1000000000000ULL) : 0;
		if (watts[i] > watts[top])
			top = i;
	}

	step = hako_div_round_even(watts[top], 12) * 12;
	for (off = hako_mv22_off_tables[top]; off->wattage; off++) {
		if (off->wattage != step)
			continue;
		for (i = 0; i < HAKO_POWER_NUM_CHAN; i++)
			watts[i] += off->offset[i];
		break;
	}

	/* an offset can push an idle shunt below zero; HakoFoundry shows that */
	for (i = 0; i < HAKO_POWER_NUM_CHAN; i++)
		uw[i] = watts[i] > 0 ? watts[i] * 1000000L : 0;
}

static long hako_power_linear(long raw, const struct hako_power_cal *cal)
{
	if (raw <= 0)
		return 0;
	return div_u64(((s64)raw * 1000 - cal->intercept_x1000) * 12000000ULL,
		       cal->slope_x1000);
}

void hako_power_from_raw(u8 hw_major, u8 hw_minor,
			 const long raw[HAKO_POWER_NUM_CHAN],
			 long uw[HAKO_POWER_NUM_CHAN])
{
	const struct hako_power_cal *cal = &hako_cal_2_4;
	int i;

	if (hw_major == 2 && (hw_minor == 2 || hw_minor == 3)) {
		hako_power_regression(raw, uw);
		return;
	}

	if (hw_major == 2 && hw_minor == 0)
		cal = &hako_cal_2_0;
	else if (hw_major == 2 && hw_minor == 1)
		cal = &hako_cal_2_1;

	for (i = 0; i < HAKO_POWER_NUM_CHAN; i++)
		uw[i] = hako_power_linear(raw[i], cal);
}
