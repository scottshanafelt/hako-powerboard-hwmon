// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A simulated powerboard for the test VM. It plugs itself into the kernel's
 * virtual USB host controller (vhci-hcd) and speaks the USB/IP protocol over a
 * socket pair, so the driver sees an ordinary USB device.
 *
 * Tests control it by writing lines to /run/fake:
 *   drop <cmd> <n>    ignore the next n commands of that letter
 *   late <cmd> <ms>   answer the next one that much later
 *   rxerr <errno> <n> fail the next n receives with this error
 *   halt              stall the receive endpoint until the host clears it
 *   switch <0|1>      set the reply to J:
 *   tach <n>          pulses per second to report for row 1
 * It logs every command to /run/fake.log and keeps the speeds in /run/fake.pwm
 * as "live <row2> <row3> <row1> eeprom <row2> <row3> <row1>", in percent.
 *
 * Started as "fakeboard leonardo" it never answers, like a real Leonardo.
 */
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct header {			/* USB/IP, all fields big endian */
	uint32_t command, seqnum, devid, direction, ep;
	union {
		struct {
			uint32_t flags, length, start, packets, interval;
			uint8_t setup[8];
		} submit;
		struct {
			uint32_t status, length, start, packets, errors;
		} ret;
		uint32_t unlink_seqnum;
		uint32_t raw[7];
	};
};

enum { CMD_SUBMIT = 1, CMD_UNLINK, RET_SUBMIT, RET_UNLINK };

static const uint8_t dev_desc[] = {
	18, 1, 0x00, 0x02, 0xef, 2, 1, 64, 0x41, 0x23, 0x36, 0x80, 0, 1, 0, 0, 0, 1
};
static const uint8_t cfg_desc[] = {
	9, 2, 75, 0, 2, 1, 0, 0xa0, 50,
	8, 11, 0, 2, 2, 2, 0, 0,		/* association */
	9, 4, 0, 0, 1, 2, 2, 0, 0,		/* control interface */
	5, 0x24, 0, 0x10, 1,
	5, 0x24, 1, 1, 1,
	4, 0x24, 2, 6,
	5, 0x24, 6, 0, 1,
	7, 5, 0x81, 3, 16, 0, 64,
	9, 4, 1, 0, 2, 10, 0, 0, 0,		/* data interface */
	7, 5, 0x02, 2, 64, 0, 0,
	7, 5, 0x83, 2, 64, 0, 0,
};

static int sock, leonardo, dtr, halted, rxerr, rxerr_count, tach = 40, sw = 1;
static int live[3] = { 90, 90, 90 }, eeprom[3] = { 0, 50, 50 };
static int drop[256], late[256];
static FILE *logf_;

static struct { uint32_t seq, len; } rx_urb[16];	/* waiting receives */
static int rx_urbs;
static struct reply { char text[64]; int64_t due; } reply[32];
static int replies;
static int64_t busy_until;

static int64_t now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static void must(int ok, const char *what)
{
	if (!ok) {
		perror(what);
		exit(1);
	}
}

static void send_ret(uint32_t cmd, uint32_t seq, int status, const void *buf,
		     int len, int in)
{
	struct header h = { .command = htonl(cmd), .seqnum = htonl(seq) };

	h.ret.status = htonl(status);
	h.ret.length = htonl(len);
	must(send(sock, &h, 48, 0) == 48, "send");
	if (in && len)
		must(send(sock, buf, len, 0) == len, "send data");
}

static void save_pwm(void)
{
	FILE *f = fopen("/run/fake.pwm.new", "w");

	fprintf(f, "live %d %d %d eeprom %d %d %d\n", live[0], live[1], live[2],
		eeprom[0], eeprom[1], eeprom[2]);
	fclose(f);
	rename("/run/fake.pwm.new", "/run/fake.pwm");
}

static void answer(char cmd, const char *text, int takes)
{
	struct reply *r = &reply[replies];

	busy_until = (busy_until > now_ms() ? busy_until : now_ms()) + takes;
	if (drop[(int)cmd]) {
		drop[(int)cmd]--;
		return;
	}
	must(replies < 32, "reply queue");
	r->due = busy_until + late[(int)cmd];
	late[(int)cmd] = 0;
	snprintf(r->text, sizeof(r->text), "%s\n", text);
	replies++;
}

static void command(char *line)
{
	char out[48];
	int v[3];

	fprintf(logf_, "%lld %s\n", (long long)now_ms(), line);
	if (!dtr || leonardo)
		return;
	/* a dropped U: or F: is one the board never saw */
	if (sscanf(line + 1, ":%d,%d,%d", &v[0], &v[1], &v[2]) == 3 &&
	    !drop[(int)line[0]]) {
		memcpy(live, v, sizeof(v));
		if (line[0] == 'F')
			memcpy(eeprom, v, sizeof(v));
		save_pwm();
	}
	switch (line[0]) {
	case 'V': answer('V', "2.5,2.5,1", 1); break;
	case 'J': answer('J', sw ? "1" : "0", 1); break;
	case 'W': answer('W', "-20,7,1510,-29", 75); break;
	case 'U': answer('U', "New PWM updated.", 1); break;
	case 'F': answer('F', "New PWM set.", 1); break;
	case 'T':
		snprintf(out, sizeof(out), "%d,0,6", tach);
		answer('T', out, 1000);
		break;
	case 'P':
		snprintf(out, sizeof(out), "%d,%d,%d", eeprom[0] * 255 / 100,
			 eeprom[1] * 255 / 100, eeprom[2] * 255 / 100);
		answer('P', out, 1);
		break;
	}
}

static void host_data(const char *buf, int len)
{
	static char line[64];
	static int n;

	for (; len--; buf++) {
		if (*buf != '\n') {
			if (n < 63)
				line[n++] = *buf;
			continue;
		}
		line[n] = 0;
		n = 0;
		command(line);
	}
}

static void control(uint32_t seq, const uint8_t *s)
{
	int want = s[6] | s[7] << 8;
	uint8_t zero[64] = { 0 };

	if (s[0] == 0x80 && s[1] == 6 && s[3] == 1)
		send_ret(RET_SUBMIT, seq, 0, dev_desc, want < 18 ? want : 18, 1);
	else if (s[0] == 0x80 && s[1] == 6 && s[3] == 2)
		send_ret(RET_SUBMIT, seq, 0, cfg_desc,
			 want < (int)sizeof(cfg_desc) ? want : (int)sizeof(cfg_desc), 1);
	else if (s[0] == 0x80 && s[1] == 6)
		send_ret(RET_SUBMIT, seq, -EPIPE, NULL, 0, 1);
	else if (s[0] & 0x80)
		send_ret(RET_SUBMIT, seq, 0, zero, want < 64 ? want : 64, 1);
	else {
		if (s[0] == 0x21 && s[1] == 0x22)
			dtr = s[2] & 1;
		if (s[0] == 0x02 && s[1] == 1 && s[4] == 0x83) {
			halted = 0;
			fprintf(logf_, "%lld clear-halt\n", (long long)now_ms());
		}
		send_ret(RET_SUBMIT, seq, 0, NULL, want, 0);
	}
}

static void pop_rx(int i)
{
	memmove(&rx_urb[i], &rx_urb[i + 1], (--rx_urbs - i) * sizeof(rx_urb[0]));
}

static void host_request(void)
{
	struct header h;
	char buf[4096];
	uint32_t ep, seq, len;
	int i;

	if (recv(sock, &h, 48, MSG_WAITALL) != 48)
		exit(0);
	seq = ntohl(h.seqnum);
	ep = ntohl(h.ep);

	if (ntohl(h.command) == CMD_UNLINK) {
		for (i = 0; i < rx_urbs; i++) {
			if (rx_urb[i].seq == ntohl(h.unlink_seqnum)) {
				pop_rx(i);
				send_ret(RET_UNLINK, seq, -ECONNRESET, NULL, 0, 0);
				return;
			}
		}
		/* covers the never-answered interrupt endpoint too */
		send_ret(RET_UNLINK, seq, -ECONNRESET, NULL, 0, 0);
		return;
	}

	len = ntohl(h.submit.length);
	if (!ntohl(h.direction) && len) {
		must(len <= sizeof(buf), "length");
		must(recv(sock, buf, len, MSG_WAITALL) == (int)len, "recv data");
	}
	if (ep == 0) {
		control(seq, h.submit.setup);
	} else if (ep == 2) {
		send_ret(RET_SUBMIT, seq, 0, NULL, len, 0);
		host_data(buf, len);
	} else if (ep == 3) {
		must(rx_urbs < 16, "too many receives");
		rx_urb[rx_urbs].seq = seq;
		rx_urb[rx_urbs++].len = len;
	}
}

static void test_request(int fifo)
{
	char buf[256], *line, *save, c;
	int a, n;

	n = read(fifo, buf, sizeof(buf) - 1);
	if (n <= 0)
		return;
	buf[n] = 0;
	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		fprintf(logf_, "%lld # %s\n", (long long)now_ms(), line);
		if (sscanf(line, "drop %c %d", &c, &a) == 2)
			drop[(int)c] = a;
		else if (sscanf(line, "late %c %d", &c, &a) == 2)
			late[(int)c] = a;
		else if (sscanf(line, "rxerr %d %d", &a, &n) == 2)
			rxerr = -a, rxerr_count = n;
		else if (!strcmp(line, "halt"))
			halted = 1;
		else if (sscanf(line, "switch %d", &a) == 1)
			sw = a;
		else if (sscanf(line, "tach %d", &a) == 1)
			tach = a;
		else
			must(0, line);
	}
}

/* Complete waiting receives that have something to report. */
static void serve_receives(void)
{
	int i, best;

	while (rx_urbs) {
		if (halted || rxerr_count) {
			int err = halted ? -EPIPE : rxerr;

			if (!halted)
				rxerr_count--;
			fprintf(logf_, "%lld rx-error %d\n", (long long)now_ms(), err);
			send_ret(RET_SUBMIT, rx_urb[0].seq, err, NULL, 0, 1);
			pop_rx(0);
			return;		/* one per loop: let the host react */
		}
		for (best = -1, i = 0; i < replies; i++)
			if (reply[i].due <= now_ms() &&
			    (best < 0 || reply[i].due < reply[best].due))
				best = i;
		if (best < 0)
			return;
		send_ret(RET_SUBMIT, rx_urb[0].seq, 0, reply[best].text,
			 strlen(reply[best].text), 1);
		pop_rx(0);
		memmove(&reply[best], &reply[best + 1],
			(--replies - best) * sizeof(reply[0]));
	}
}

int main(int argc, char **argv)
{
	int sv[2], fd, i;
	char buf[64];
	struct pollfd p[2];

	leonardo = argc > 1 && !strcmp(argv[1], "leonardo");
	must(sizeof(struct header) == 48, "header size");
	logf_ = fopen("/run/fake.log", "a");
	must(!!logf_, "/run/fake.log");
	setvbuf(logf_, NULL, _IOLBF, 0);
	save_pwm();
	unlink("/run/fake");
	must(!mkfifo("/run/fake", 0600), "mkfifo");
	must(!socketpair(AF_UNIX, SOCK_STREAM, 0, sv), "socketpair");

	fd = open("/sys/devices/platform/vhci_hcd.0/attach", O_WRONLY);
	must(fd >= 0, "vhci attach");
	snprintf(buf, sizeof(buf), "0 %d 65537 2", sv[1]);	/* full speed */
	must(write(fd, buf, strlen(buf)) > 0, "vhci attach");
	close(fd);
	close(sv[1]);
	sock = sv[0];

	p[0] = (struct pollfd){ .fd = sock, .events = POLLIN };
	p[1] = (struct pollfd){ .fd = open("/run/fake", O_RDWR), .events = POLLIN };
	if (daemon(0, 1))
		return 1;
	for (;;) {
		int64_t wait = -1;

		for (i = 0; i < replies; i++) {
			int64_t d = reply[i].due - now_ms();

			if (d < 0)
				d = 0;
			if (wait < 0 || d < wait)
				wait = d;
		}
		if (rx_urbs && (halted || rxerr_count))
			wait = 0;
		if (!rx_urbs && wait == 0)
			wait = 20;	/* nowhere to put the reply yet */
		poll(p, 2, wait);
		if (p[1].revents & POLLIN)
			test_request(p[1].fd);
		if (p[0].revents)
			host_request();
		serve_receives();
	}
}
