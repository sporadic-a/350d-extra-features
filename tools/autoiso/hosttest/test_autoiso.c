/* Host test for 350d/autoiso.c: run tools/autoiso/hosttest/run.sh.
 *
 * Runs the real task (left with longjmp at the end of each scenario) against
 * a fake MPU that works like the real one:
 *  - one command buffer, handled only when the main task is free;
 *  - the monitor's loop keeps its stack frame in RAM, answers, and returns if
 *    the id byte in the frame is C9, whoever put it there;
 *  - only the C9 command reloads the settings from the EEPROM; the user's
 *    changes are saved there after 7 s;
 *  - inside the loop nothing else runs: no metering, and a shot waits;
 *  - a metering pass takes over the ISO setting, and 60 ms later has the new
 *    Tv and Av, by the rules of the mode; AE lock keeps the brightness.
 * Checked in every scenario: only the allowed commands and writes, the right
 * ISO, the monitor never left open, no visit during a shot, no reload unless
 * something was broken on purpose. */
#include <math.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

static int cm[0x140 / 4];                       /* cameraMode */
#define CAMERA_MODE cm
#include "autoiso.c"

static int failures, checks;
static void check(int ok, const char *what) {
	checks++;
	if (!ok) { printf("  FAIL (check %d): %s\n", checks, what); failures++; }
}

/* time */
static long now_ms, run_until, clock_skew;
static jmp_buf stop;
unsigned long tickGet(void) { return (unsigned long)(now_ms / 10); }
time_t time(time_t *t) { return (now_ms + clock_skew) / 1000; }
int CreateTask(const char *n, int p, int s, void *e, long a) { return 0; }

/* the fake MPU */
static u8 ram[0x4000];                          /* 0xFFFF8000-0xFFFFBFFF */
#define B(a) ram[(a) - 0xFFFF8000u]
static long frame_sp;
static u32 loop_ra;
static u8 buf[24], pending[32];
static int buf_event, in_loop, have_pending;
static long loop_start, loop_longest, busy_until;
static int silent, refuse_open, drop_close, refuse_write, drop_exit, bad_read, refuse_iso;
static int half, ael, focal, light, frozen, comp;
static int av_ram, av_eeprom, iso_eeprom, reloads;
static long av_time;
static int bad, wrong_iso, iso_writes, put_backs, opens, n_c9;
static long open_at[600];
static int shot_on, shots_n, shot_iso[16];
static long shot_late, press_at, pass_end;
static int in_pass, line, adep_av, pass_ms, safety, bias;                 /* line: how P picks Av */


static u32 rd(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void wrb(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void wrl(u8 *p, u32 v) { p[3] = v >> 24; p[2] = v >> 16; p[1] = v >> 8; p[0] = v; }

/* How the camera exposes a total (Tv + Av) in each mode. Lens f/2.8-f/22. */
static void expose(int total, int *tv, int *av) {
	int a, m = cm[0];
	if (m == 2) a = av_ram;
	else if (m == 1) a = total - cm[7];
	else if (m == 5) a = adep_av;
	else {
		int start = line == 1 ? 96 : 104 + (focal > 60 ? 8 : 0);
		a = line == 0 || total < start + 0x20 ? 0x20 : 0x20 + (total - start - 0x20) / 2;
	}
	if (a < 0x20) a = 0x20;
	if (a > 0x50) a = 0x50;
	*av = a;
	*tv = m == 1 && !(safety && total - cm[7] < 0x20) ? cm[7] : total - a;
	if (*tv < 0x10) *tv = 0x10;
	if (*tv > 0x98) *tv = 0x98;
}

/* Is an ISO high enough? Worked out from the seconds and f-numbers. */
static int enough(int iso, double tol) {
	int tv, av, total = B(0xFFFFB5EBu) + iso - 56 - comp + bias;
	if (cm[0] == 1) return total - cm[7] >= 0x20;
	if (cm[0] == 2) tv = total - av_ram; else expose(total, &tv, &av);
	return pow(2, (tv - 56) / 8.0) >= focal * 1.6 * tol;
}
static int right_iso(double tol) {
	int iso;
	for (iso = 0x48; iso < autoiso_max; iso += 8) if (enough(iso, tol)) return iso;
	return autoiso_max;
}

int SendToIntercomBuf(int id, int len, const void *b) {
	if (id == 0xC8 || id == 0xC9) { if (len != 4 || rd(b)) bad++; }
	else if (id == 0xCA) { if (len != 12) bad++; }
	else if (id == 0xCB) { if (len != 17) bad++; }
	else { bad++; return 0; }
	if (id == 0xC8) {
		if (shot_on) bad++;
		if (opens < 600) open_at[opens] = now_ms;
		opens++;
	}
	if (id == 0xC9) n_c9++;
	buf[0] = len + 2; buf[1] = id; memcpy(buf + 2, b, len);
	buf_event = 1;
	return 0;
}

static void mpu(void) {
	u8 *f = ram + frame_sp + 4;
	u32 addr, n, sum = 0;
	int k, id;

	B(0xFFFFB540u) = (half ? 0x80 : 0) | (ael ? 0x20 : 0) | 0x12;
	if (!in_loop) {
		if (!frozen) B(0xFFFFB5EBu) = light;
		if (cm[0] == 2) B(0xFFFFB599u) = av_ram;
		B(0xFFFFB5C0u) = focal; B(0xFFFFB5C1u) = focal >> 8;
		B(0xFFFFB59Au) = 0x50; B(0xFFFFB59Bu) = 0x20;
		if (B(0xFFFFB59Du) != B(0xFFFFB706u) && !in_pass) { in_pass = 1; pass_end = now_ms + pass_ms; B(0xFFFFB59Du) = B(0xFFFFB706u); }
		if (in_pass && now_ms >= pass_end) in_pass = 0;
		if (!in_pass) {
			int tv, av;
			expose(B(0xFFFFB5EBu) + B(0xFFFFB59Du) - 56 - comp + bias, &tv, &av);
			B(0xFFFFB598u) = tv; B(0xFFFFB599u) = av;
		}
		if (av_ram != av_eeprom && now_ms - av_time >= 7000) av_eeprom = av_ram;
	}
	if (silent || !buf_event || now_ms < busy_until) return;
	if (!in_loop) { in_loop = 1; loop_start = now_ms; wrl(ram + frame_sp + 104, loop_ra); }
	buf_event = 0;
	id = buf[1];
	f[0] = buf[0]; f[1] = id; wrl(f + 4, rd(buf + 2));
	memset(pending, 0, sizeof(pending));
	pending[0] = 6; pending[1] = id;
	have_pending = 1;
	switch (id) {
	case 0xC8: pending[5] = refuse_open ? 5 : 0; break;
	case 0xC9:
		av_ram = av_eeprom; B(0xFFFFB706u) = iso_eeprom; reloads++;
		if (drop_close > 0) { drop_close--; have_pending = 0; }
		break;
	case 0xCA:
		addr = rd(buf + 6); n = rd(buf + 10);
		wrl(f + 8, addr); wrl(f + 12, n);
		if (rd(buf + 2) != 1 || n != 16 || addr < 0xFFFF8000u || addr > 0xFFFFBFF0u) { bad++; break; }
		pending[0] = 30; wrb(pending + 6, n);
		memcpy(pending + 10, ram + (addr - 0xFFFF8000u), 16);
		for (k = 0; k < 16; k++) sum += pending[10 + k];
		wrb(pending + 26, bad_read && addr == (u32)bad_read ? sum : ~sum);
		break;
	case 0xCB:
		addr = rd(buf + 6); n = rd(buf + 10);
		wrl(f + 8, addr); wrl(f + 12, n);
		if (rd(buf + 2) != 1 || n != 1 || rd(buf + 15) != ~(u32)buf[14] || frame_sp != 0x498 || loop_ra != 0x35040) { bad++; break; }
		if (addr == 0xFFFF849Du && buf[14] == 0xC9) {
			if (refuse_write) pending[5] = 5; else ram[0x49D] = 0xC9;
			if (drop_exit) have_pending = 0;
		} else if (addr == 0xFFFFB706u) {
			if (shot_on) bad++;
			/* (a new press can overlap the putting back) */
			if (half && autoiso_max && (cm[0] <= 2 || cm[0] == 5) && !(buf[14] == cm[10] && now_ms - press_at < 100)) { iso_writes++; if ((cm[0] == 1 || cm[0] == 2) && buf[14] != right_iso(0.9999)) wrong_iso++; }
			else { put_backs++; if (buf[14] != cm[10]) wrong_iso++; }
			if (refuse_iso) pending[5] = 5; else B(0xFFFFB706u) = buf[14];
		} else bad++;
		break;
	}
	if (f[1] == 0xC9) {
		in_loop = 0;
		if (now_ms - loop_start > loop_longest) loop_longest = now_ms - loop_start;
	}
}

/* the script */
enum { PRESS, STAR, REL, BUSY, SHOT, SHOT_E, AV, ISO, LIGHT, ZOOM, COMP, MODE, MPU_ISO_IS, REFUSE, CPU_ISO, ENABLE, TV };
typedef struct { long ms; int kind, v; } ev_t;
static ev_t evs[600];
static int nevs, next_ev, went_on;
static void ev(long ms, int kind, int v) { evs[nevs].ms = ms; evs[nevs].kind = kind; evs[nevs++].v = v; }
static void deliver(const u8 *m) { if (!autoiso_on_message((const char *)m)) went_on++; else if (m[1] < 0xC8) bad++; }
static void msg(int id, int v) { u8 m[4]; m[0] = 4; m[1] = id; m[2] = v; m[3] = 1; deliver(m); }
static void events(void) {
	while (next_ev < nevs && evs[next_ev].ms <= now_ms) {
		ev_t *e = &evs[next_ev];
		if (in_loop && (e->kind == BUSY || e->kind == SHOT)) return;    /* a shot waits for the main task */
		next_ev++;
		switch (e->kind) {
		case PRESS: half = 1; press_at = now_ms; if (e->v) msg(0x80, 0); break;
		case STAR: ael = 1; if (cm[0xB0 / 4] == 0) frozen = 1; if (e->v) msg(0x80, 0); break;
		case REL: if (e->v & 1) half = 0; if (e->v & 2) ael = 0; if (e->v & 4) frozen = 0; break;
		case BUSY: busy_until = now_ms + e->v; break;
		case SHOT: if (now_ms - e->ms > shot_late) shot_late = now_ms - e->ms;
			shot_on = 1; if (shots_n < 16) shot_iso[shots_n++] = B(0xFFFFB59Du); if (e->v) msg(0x82, 0); break;
		case SHOT_E: shot_on = 0; msg(0x84, 0); if (!ael) frozen = 0; break;
		case AV: av_ram = e->v; av_time = now_ms; msg(0x09, e->v); break;
		case ISO: B(0xFFFFB706u) = e->v; cm[10] = e->v; msg(0x0B, e->v); break;
		case LIGHT: light = e->v; break;
		case ZOOM: focal = e->v; break;
		case COMP: comp = e->v; cm[9] = e->v & 0xFF; break;
		case MODE: cm[0] = e->v; break;
		case MPU_ISO_IS: B(0xFFFFB706u) = e->v; break;
		case CPU_ISO: cm[10] = e->v; break;
		case REFUSE: refuse_iso = e->v; break;
		case TV: cm[7] = e->v; break;
		case ENABLE: autoiso_max = e->v; break;
		}
	}
}
void SleepTask(long ms) {
	long end = now_ms + ms;
	while (now_ms < end) {
		now_ms += 10;
		events();
		mpu();
		if (have_pending) { have_pending = 0; deliver(pending); }
		if (now_ms >= run_until && (!in_loop || now_ms >= run_until + 200)) longjmp(stop, 1);
	}
}

static void reset(void) {
	now_ms = clock_skew = 0;
	memset(ram, 0, sizeof(ram)); memset(cm, 0, sizeof(cm));
	frame_sp = 0x498; loop_ra = 0x35040;
	buf_event = in_loop = have_pending = 0; loop_longest = busy_until = 0;
	silent = refuse_open = drop_close = refuse_write = drop_exit = bad_read = refuse_iso = 0;
	half = ael = frozen = comp = 0; focal = 55; light = 134;
	av_ram = av_eeprom = 0x30; iso_eeprom = 0x58; av_time = 0; reloads = 0;
	bad = wrong_iso = iso_writes = put_backs = opens = n_c9 = 0;
	shot_on = shots_n = 0; shot_late = press_at = 0;
	nevs = next_ev = went_on = 0;
	in_pass = line = safety = bias = 0; pass_ms = 60; adep_av = 0x30; pass_end = 0; B(0xFFFFB59Du) = 0x58;
	cm[0] = 2; cm[7] = 0x60; cm[10] = 0x58; B(0xFFFFB706u) = 0x58;    /* Av, ISO 400 */
	autoiso_init();
	autoiso_max = 0x68;
}
static int iso(void) { return B(0xFFFFB706u); }
static void run(long until) {
	run_until = until;
	if (!setjmp(stop)) autoiso_task();
}
static void common(void) {
	check(!bad, "only allowed commands and writes, none during a shot");
	check(!wrong_iso, "every ISO written is the right one");
	check(!in_loop, "monitor closed");
	check(!n_c9 && !reloads, "no C9, no reload");
}
static void run_to(long until, int want, const char *what) {
	char m[160];
	run(until);
	sprintf(m, "%s: ISO code %02X, want %02X", what, iso(), want);
	check(iso() == want, m);
}

static void hold(void) {
	int k;
	printf("A held half-press: light, zoom, compensation, aperture\n");
	/* 55 mm needs 1/88: code 108. ISO = 108 - 134 + 48 + 56 = 78 -> 0x50 */
	reset(); ev(2500, AV, 0x31); ev(2600, AV, 0x30); ev(3000, PRESS, 1); run_to(3500, 0x50, "ISO 200"); common();
	check(open_at[0] >= 3050 && open_at[0] <= 3080, "first visit 50 to 80 ms after the press");
	reset(); ev(3000, PRESS, 1); ev(4000, LIGHT, 118); run_to(4400, 0x60, "2 stops darker"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, LIGHT, 60); run_to(4400, 0x68, "very dark"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, LIGHT, 200); run_to(4400, 0x48, "very bright"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, ZOOM, 17); run_to(4400, 0x48, "zoomed out"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, ZOOM, 200); run_to(4400, 0x60, "zoomed in"); common();
	reset(); ev(3000, COMP, 8); ev(3000, PRESS, 1); run_to(3500, 0x58, "+1 compensation"); check(put_backs == 0, "ISO 400 was set already"); common();
	reset(); ev(3000, COMP, -8); ev(3000, PRESS, 1); run_to(3500, 0x48, "-1 compensation"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, AV, 0x40); run_to(4400, 0x60, "2 stops smaller aperture"); common();
	check(av_ram == 0x40, "the fresh aperture change is kept");
	reset(); ev(3000, PRESS, 1); ev(20000, REL, 1); run_to(25000, 0x58, "after 17 s"); common();
	check(iso_writes == 1 && put_backs == 1, "written only when needed");
	for (k = 2; k < opens - 1; k++)
		check(open_at[k] - open_at[k - 1] >= 240 && open_at[k] - open_at[k - 1] <= 300, "a visit every 0.24 to 0.3 s");
	{ char m[60]; sprintf(m, "longest visit %ld ms (at most 90)", loop_longest); check(loop_longest <= 90, m); }
	reset(); ev(2500, AV, 0x38); ev(3000, PRESS, 1); ev(5000, REL, 1); run(15000); common();
	check(av_ram == 0x38 && av_eeprom == 0x38, "a change just before the press survives and is saved");
}

/* P, Tv and A-DEP: from any ISO, light, compensation and zoom, the ISO has to
 * settle quickly, be high enough and at most one stop higher than needed. */
static void modes(void) {
	static const int own[] = { 0x48, 0x5B, 0x68, 0x6F }, mms[] = { 17, 55, 200 }, maxs[] = { 0x58, 0x68, 0x6F };
	static const int tvs[] = { 0x10, 0x68, 0x80, 0x98 };
	int m, o, c, z, l, x, lines, n = 0, slow = 0, low = 0, high = 0, flip = 0, dirty = 0;
	printf("P, Tv and A-DEP\n");
	for (m = 0; m <= 5; m == 1 ? m = 5 : m++) for (o = 0; o < 4; o++) for (c = -8; c <= 8; c += 8) for (z = 0; z < 3; z++)
	for (x = 0; x < 3; x++) for (l = 70; l <= 190; l += 10) for (lines = 0; lines < (m == 5 ? 1 : m == 1 ? 4 : 3); lines++) {
		int at1, w1;
		reset(); cm[0] = m; cm[10] = own[o]; B(0xFFFFB706u) = own[o]; focal = mms[z]; light = l; autoiso_max = maxs[x];
		if (m == 1) cm[7] = tvs[lines]; else line = lines;
		comp = c; cm[9] = c & 0xFF;
		ev(3000, PRESS, 1);
		run(4000); at1 = iso(); w1 = iso_writes;
		if (!enough(at1, 0.998) && at1 != autoiso_max) low++;
		if (at1 > 0x48 && at1 > right_iso(0.998) + 8) high++;
		if (m == 1 && at1 != right_iso(0.9999)) low++;
		if (w1 > 4) slow++;
		nevs = next_ev = 0; ev(6000, REL, 1);
		if (setjmp(stop) == 0) { run_until = 5900; while (1) { pressed = 0; visits(); } }
		if (iso() != at1 || iso_writes != w1) flip++;
		pressed = 1;
		run(7000);
		if (iso() != own[o] || bad || wrong_iso || n_c9 || in_loop || reloads) dirty++;
		n++;
	}
	printf("  %d cases\n", n);
	{ char t[120]; sprintf(t, "low %d, high %d, slow %d, flipping %d, not clean %d", low, high, slow, flip, dirty); check(!low && !high && !slow && !flip && !dirty, t); }
	reset(); cm[0] = 0; line = 2; ev(3000, PRESS, 1); ev(4000, LIGHT, 118); run(5000); check(enough(iso(), 0.998), "P follows the light"); common();
	reset(); cm[0] = 0; ev(3000, PRESS, 1); ev(4000, ZOOM, 200); run(5000); check(enough(iso(), 0.998), "P follows the zoom"); common();
	reset(); cm[0] = 5; ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4400, REL, 2); ev(4500, ZOOM, 200); run(6000); check(iso() == 0x50, "AE lock in A-DEP"); common();
	reset(); cm[0] = 1; cm[7] = 0x68; ev(3000, PRESS, 1); ev(4000, TV, 0x80); run_to(5000, 0x58, "Tv changed to 1/500 while held"); common();
	for (m = 3; m <= 14; m++) if (m != 5) { reset(); cm[0] = m; ev(3000, PRESS, 1); run_to(5000, 0x58, "other modes"); check(!iso_writes && !put_backs, "M, bulb and the basic zone: nothing written"); common(); }
	reset(); cm[0] = 0; ev(3000, PRESS, 1); ev(4000, MODE, 3); run_to(5000, 0x58, "P to M: the user's ISO back"); common();
	/* the new ISO is there well before its Tv */
	for (l = 0; l < 3; l++) { reset(); cm[0] = 0; line = l; pass_ms = 400; ev(3000, PRESS, 1); ev(4000, LIGHT, 118); run(6500);
		check(enough(iso(), 0.998) && iso_writes <= 4, "P with a slow metering pass"); common(); }
	reset(); cm[0] = 0; line = 0; pass_ms = 400; B(0xFFFFB706u) = cm[10] = 0x48; B(0xFFFFB59Du) = 0x48; light = 102; ev(3000, PRESS, 1); run(6500);
	check(iso() == 0x60 && iso_writes == 1, "P, wide open, slow metering: right at once"); common();
	reset(); cm[0] = 1; cm[7] = 0x88; safety = 1; ev(3000, PRESS, 1); run_to(5000, 0x60, "Tv with safety shift: for the user's Tv"); common();
	reset(); light = 0; ev(3000, PRESS, 1); run_to(4000, 0x58, "no metering value yet"); check(!iso_writes, "nothing written"); common();
	/* a bare lamp (IMG_3758): the camera exposes differently from b */
	for (l = 0; l < 3; l++) for (c = -12; c <= 12; c += 4) for (x = 0; x < 2; x++) {
		reset(); cm[0] = x ? 5 : 0; line = l; bias = c; light = 144; ev(3000, PRESS, 1); ev(5000, LIGHT, 110); run(4500);
		check(enough(iso(), 0.998) && iso() <= right_iso(0.998) + 8, "P and A-DEP, a contrasty scene");
		run_until = 7000; if (!setjmp(stop)) { pressed = 0; visits(); }
		check((enough(iso(), 0.998) || iso() == autoiso_max) && iso() <= right_iso(0.998) + 8, "the same, then darker"); common(); }
	/* the menu */
	reset(); autoiso_max = 0; { static const int up[] = { 0x58, 0x60, 0x68, 0x6F, 0x6F }, down[] = { 0x68, 0x60, 0x58, 0, 0 }; int k;
		for (k = 0; k < 5; k++) { autoiso_step(1); check(autoiso_max == up[k], "a step up"); }
		for (k = 0; k < 5; k++) { autoiso_step(0); check(autoiso_max == down[k], "a step down"); } }
	autoiso_set_max(0x60); check(autoiso_max == 0x60, "800 from the settings file");
	autoiso_set_max(1); check(autoiso_max == 0, "nonsense in the settings file: off");
	reset(); autoiso_max = 0x58; ev(3000, PRESS, 1); ev(3500, LIGHT, 70); run_to(4000, 0x58, "maximum 400"); common();
	reset(); autoiso_max = 0x6F; ev(3000, PRESS, 1); ev(3500, LIGHT, 70); run_to(4000, 0x6F, "maximum 3200"); check(iso_writes == 2, "3200 written once"); common();
	reset(); autoiso_max = 0x6F; ev(3000, PRESS, 1); ev(3500, LIGHT, 70); ev(4500, ENABLE, 0x60); run_to(5000, 0x60, "maximum lowered while held"); common();
}

static void release(void) {
	printf("The user's ISO comes back\n");
	reset(); ev(3000, PRESS, 1); ev(5000, REL, 1); run_to(5400, 0x58, "0.4 s after the release"); common();
	reset(); ev(2000, ISO, 0x6F); ev(3000, PRESS, 1); ev(5000, REL, 1); run_to(5400, 0x6F, "ISO 3200"); common();
	reset(); ev(3000, PRESS, 1); ev(5000, REL, 1); ev(5010, ISO, 0x68); run_to(7000, 0x68, "ISO set by hand at once"); common();
	reset(); ev(3000, PRESS, 1); ev(5000, REL, 1); ev(5010, ISO, 0x50); run_to(7000, 0x50, "set by hand to the same as auto ISO's"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, REFUSE, 1); ev(4000, LIGHT, 118); ev(4400, REL, 1); ev(4420, REFUSE, 0); run_to(8000, 0x58, "the last ISO was refused"); common();
	reset(); ev(3000, PRESS, 1); ev(5000, REL, 1); ev(5100, PRESS, 1); ev(7000, REL, 1); run_to(8000, 0x58, "pressed again at once"); common();
	reset(); ev(3000, PRESS, 1); ev(3040, REL, 1); run_to(6000, 0x58, "a tap"); check(!iso_writes && opens <= 2, "a tap writes nothing"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, MODE, 0); ev(4000, REL, 1); run_to(6000, 0x58, "mode dial turned"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, REL, 1); ev(4000, MODE, 9); ev(4000, MPU_ISO_IS, 0x4B); ev(4000, CPU_ISO, 0x4B);
	run_to(6000, 0x4B, "another mode's ISO is left alone"); check(!put_backs, "nothing written there");
	run_until = 9000; nevs = next_ev = 0; ev(6100, MODE, 2); ev(6100, MPU_ISO_IS, 0x50); ev(6500, PRESS, 1); ev(7500, REL, 1); ev(7400, CPU_ISO, 0x58);
	run_to(9000, 0x58, "back in Av: put back then");
	reset(); ev(3000, PRESS, 1); ev(4000, REFUSE, 1); ev(4000, REL, 1); ev(5500, REFUSE, 0); run_to(9000, 0x58, "after two refused writes"); check(!bad && !in_loop, "clean");
	reset(); autoiso_max = 0; ev(3000, PRESS, 1); run_to(5000, 0x58, "switched off"); check(!opens, "off: no visit at all"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, ENABLE, 0); run_to(5000, 0x58, "switched off meanwhile"); common();
	reset(); ev(2000, CPU_ISO, 0); ev(3000, PRESS, 1); ev(5000, REL, 1); run_to(7000, 0x58, "no sensible ISO to go back to"); check(!iso_writes, "so nothing written"); common();
	reset(); ev(2000, ZOOM, 0); ev(3000, PRESS, 1); run_to(5000, 0x58, "lens without a focal length"); common();
	reset(); ev(500, PRESS, 1); ev(1200, REL, 1); run_to(2500, 0x58, "a press right after power-on"); check(!opens, "no visit in the first 2 s"); common();
}

static void ae_lock(void) {
	printf("AE lock\n");
	/* * during the half-press: the ISO stays, whatever changes */
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4150, REL, 2);
	ev(5000, LIGHT, 70); ev(5000, ZOOM, 200); ev(5000, COMP, 8); run_to(9000, 0x50, "* during the half-press"); check(iso_writes == 1, "one write, before the lock"); common();
	/* the same without a message for the *, held 0.4 s */
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 0); ev(4400, REL, 2); ev(5000, ZOOM, 200); run_to(9000, 0x50, "* without its own message"); common();
	/* released: the ISO stays while the lock lasts, then goes back */
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4150, REL, 3); ev(5000, ZOOM, 200); run_to(7500, 0x50, "released, still locked"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4150, REL, 3); ev(8500, REL, 4); run_to(11500, 0x58, "the lock ran out"); common();
	/* recompose and press again within the lock */
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4150, REL, 3); ev(6000, ZOOM, 200); ev(6500, PRESS, 1); run_to(9000, 0x50, "pressed again while locked"); common();
	/* * first */
	reset(); ev(3000, STAR, 1); ev(3150, REL, 2); ev(5000, PRESS, 1); run_to(7000, 0x58, "* first: the user's ISO stays"); check(!iso_writes, "no write"); common();
	reset(); ev(3000, STAR, 1); ev(3150, REL, 2); ev(8000, REL, 4); ev(12000, PRESS, 1); run_to(13000, 0x50, "* long ago"); common();
	/* the same, the processor slept in between: ticks stood still */
	reset(); ev(3000, STAR, 1); ev(3150, REL, 2);
	run(3600); clock_skew = 20000; nevs = next_ev = 0; ev(3700, REL, 4); ev(3800, PRESS, 1); run_to(4500, 0x50, "* long ago, asleep since"); common();
	/* a shot ends the lock, unless * is still held */
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(4150, REL, 2); ev(5000, BUSY, 200); ev(5000, SHOT, 1); ev(5200, SHOT_E, 1); ev(5250, REL, 1);
	run_to(7000, 0x58, "after the shot"); check(shot_iso[0] == 0x50, "the shot had the locked ISO"); common();
	reset(); ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(5000, BUSY, 200); ev(5000, SHOT, 1); ev(5200, SHOT_E, 1); ev(5500, ZOOM, 200);
	run_to(9000, 0x50, "* held through the shot"); common();
	/* C.Fn 4: * isn't AE lock */
	reset(); cm[0xB0 / 4] = 1; ev(3000, PRESS, 1); ev(4000, STAR, 1); ev(5000, ZOOM, 200); run_to(6000, 0x60, "C.Fn 4 at 1: goes on"); common();
}

static void shots(void) {
	long t;
	int k, d = 0, late = 0, wrong = 0, dirty = 0;
	printf("Shots\n");
	reset(); ev(3000, PRESS, 1);
	for (k = 0, t = 5000; k < 4; k++, t += 350) { ev(t, BUSY, 200); ev(t, SHOT, k == 0); if (k == 0) ev(t, ZOOM, 200); }
	ev(t, SHOT_E, 1); run_to(8500, 0x60, "auto ISO goes on after the burst"); common();
	for (k = 0; k < 4; k++) check(shot_iso[k] == 0x50, "one ISO for the burst");
	/* a full press at every moment */
	for (t = 3000; t < 4500; t += 10) {
		reset(); ev(2500, AV, 0x38); ev(3000, PRESS, 1); ev(3050, LIGHT, 126);
		ev(t, BUSY, 1500); ev(t + 30, SHOT, 1); ev(t + 1500, SHOT_E, 1); ev(t + 1520, REL, 1);
		run(t + 6000);
		if (shot_late > late) late = shot_late;
		if (iso() != 0x58 || av_ram != 0x38) wrong++;
		if (bad || in_loop || n_c9 || reloads || wrong_iso) dirty++;
		if (t == 3270) d = shot_iso[0];
	}
	{ char m[60]; sprintf(m, "a shot delayed %d ms (at most 90)", late); check(late <= 90, m); }
	check(!wrong, "the user's ISO and aperture always there in the end");
	check(!dirty, "always clean");
	check(d == 0x68 || d == 0x60, "a shot 0.3 s after the press has auto ISO");
	reset(); ev(3000, PRESS, 1); ev(4000, SHOT, 1); ev(4100, REL, 1); shot_on = 0; run(39000); check(opens > 0, "no end of the shot"); 
}

static void fault(const char *name, int *what, int v, int min_c9) {
	char m[100];
	reset(); *what = v;
	ev(3000, PRESS, 1); ev(9000, REL, 1);
	run(10000);
	sprintf(m, "%s: %d C9, open %d, bad %d, wrong %d", name, n_c9, in_loop, bad, wrong_iso);
	check(n_c9 >= min_c9 && !in_loop && !bad && !wrong_iso, m);
}
static void faults(void) {
	static const u32 at[] = { 0xFFFF849Cu, 0xFFFF84F8u, 0xFFFFB540u, 0xFFFFB598u, 0xFFFFB5B8u, 0xFFFFB5E8u, 0xFFFFB700u };
	int k, sp = 0x4B0;
	printf("Faults\n");
	fault("open refused", &refuse_open, 1, 1);
	fault("exit refused", &refuse_write, 1, 1);
	fault("exit not answered", &drop_exit, 1, 1);
	fault("ISO refused", &refuse_iso, 1, 0);
	fault("close not answered", &drop_close, 2, 0);
	for (k = 0; k < 7; k++) fault("a read fails", &bad_read, (int)at[k], k < 2);
	reset(); frame_sp = sp; ev(3000, PRESS, 1); run(6000); check(!bad && !iso_writes && !in_loop && n_c9 == 1, "stack somewhere else: C9, nothing written");
	reset(); loop_ra = 0x35044; ev(3000, PRESS, 1); run(6000); check(!bad && !iso_writes && !in_loop && n_c9 == 1, "another return address: C9, nothing written");
	reset(); ev(3000, BUSY, 3000); ev(3000, PRESS, 1); run(9000); check(!bad && !in_loop, "MPU busy for 3 s");
	reset(); silent = 1; ev(3000, PRESS, 1); run(30000); check(opens == 1 && n_c9 >= 15 && n_c9 <= 30, "MPU silent: C9 again and again, no second open");
}

static void calc(void) {
	int mm, b, av, c, off = 0;
	printf("The calculation for 1-1200 mm, all brightnesses, f/1-f/45, -2 to +2\n");
	reset();
	for (mm = 1; mm <= 1200; mm++) for (b = 1; b < 255; b += 3) for (av = 8; av <= 96; av += 8) for (c = -16; c <= 16; c += 8) {
		ae_t a; int w;
		memset(&a, 0, sizeof(a)); a.mm = mm; a.b = b; a.av = av;
		w = wanted_iso(AE_MODE_AV, &a, c, 0x68);
		focal = mm; comp = c; B(0xFFFFB5EBu) = b; av_ram = av;
		if (w != right_iso(0.9999) && w != right_iso(0.998) && w != right_iso(1.002)) off++;
	}
	check(!off, "same as the independent calculation (shutter within 0.2%)");
}

int main(void) {
	hold(); modes(); release(); ae_lock(); shots(); faults(); calc();
	printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
	return failures != 0;
}
