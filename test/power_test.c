// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Check src/hako_power.c against the expected values in power_vectors.csv.
 * Each line: hw_major,hw_minor,raw1..raw4,uw1..uw4
 */
#include <stdio.h>
#include <stdlib.h>

#include "../src/hako_power.h"

int main(int argc, char **argv)
{
	FILE *f = argc > 1 ? fopen(argv[1], "r") : NULL;
	long raw[4], want[4], got[4];
	int maj, min, line = 0, bad = 0, i;
	char buf[256];

	if (!f) {
		fprintf(stderr, "usage: power_test power_vectors.csv\n");
		return 2;
	}
	while (fgets(buf, sizeof(buf), f)) {
		line++;
		if (buf[0] == '#')
			continue;
		if (sscanf(buf, "%d,%d,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld",
			   &maj, &min, &raw[0], &raw[1], &raw[2], &raw[3],
			   &want[0], &want[1], &want[2], &want[3]) != 10) {
			fprintf(stderr, "line %d: malformed\n", line);
			return 2;
		}
		hako_power_from_raw(maj, min, raw, got);
		for (i = 0; i < 4; i++) {
			/* the linear calibrations truncate to a whole microwatt */
			if (labs(got[i] - want[i]) <= 1)
				continue;
			printf("line %d: HW %d.%d shunt %d raw %ld: got %ld uW, want %ld uW\n",
			       line, maj, min, i + 1, raw[i], got[i], want[i]);
			bad++;
		}
	}
	fclose(f);
	if (!line) {
		fprintf(stderr, "no vectors read\n");
		return 2;
	}
	printf("%d lines checked, %d mismatches\n", line, bad);
	return bad ? 1 : 0;
}
