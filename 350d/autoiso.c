/*
 * autoiso - live auto ISO, firmware 1.0.3. See autoiso.h.
 *
 * While the half-press is held, sets the lowest ISO from 100 to the user's
 * maximum that
 *  - in Av, P and A-DEP gives a shutter speed of 1/(1.6 x focal length) or
 *    faster;
 *  - in Tv lets the lens open far enough for the user's shutter speed.
 * Follows the light, the zoom, the settings and exposure compensation.
 * Afterwards the user's own ISO is put back. Not in M or the basic zone.
 *
 * The exposure is worked out by the MPU, the camera's second processor. The
 * values it uses, and its ISO setting, are only in its own RAM. Its built-in
 * debug monitor can read and write that RAM; the commands go over the normal
 * link between the two processors (SendToIntercomBuf):
 *   C8 [BE32 0]                        open
 *   C9 [BE32 0]                        close
 *   CA [BE32 1][BE32 address][BE32 n]  read n bytes
 *   CB [BE32 1][BE32 address][BE32 n][data][BE32 ~sum of data]  write
 * Each is answered with its own id and a status, 0 = OK.
 *
 * Closing the monitor. The MPU serves it inside its main task, which does
 * nothing else until the monitor is closed: no focus, metering or shutter.
 * So it's opened only for a short visit (70 to 90 ms) and never left open.
 * But C9 also reloads all settings from the EEPROM, and the MPU saves a
 * changed setting there only about 7 s later, so a fresh change by the user
 * would be lost. The way out without the reload: the monitor's loop (MPU
 * 0x2DA5C) copies each command's id to a byte on its stack, runs the
 * command, answers, then looks at that byte and returns if it is C9. A write
 * of C9 to that byte is answered as a write, and the loop then returns by
 * itself. Before that write the stack is checked. C9 is only used if
 * something goes wrong, and then repeated until it's answered.
 *
 * When. First visit FIRST_DELAY after a half-press begins (message 0x80): the
 * brightness is right by then, and a quick full press starts the shot only
 * about 300 ms after it. Then one every VISIT_PERIOD. None from the start of
 * a shot (0x82) until SHOT_QUIET after its end (0x84), so a burst keeps one
 * ISO. The brightness is locked by the camera itself during the half-press
 * in One Shot AF with evaluative metering; the zoom still counts.
 *
 * AE lock. If the * button is AE lock (C.Fn 4 at 0), the ISO isn't touched
 * from the moment it's pressed, until a shot, or until LOCK_S after the
 * buttons are released. The lock itself isn't visible to us, only the button.
 *
 * The user's ISO is the main CPU's (it isn't told about our writes) when the
 * ISO is first changed, or the last one set by hand since (message 0x0B). It's
 * only put back if the MPU still has an ISO written here: a turn of the mode
 * dial can bring in another one. The MPU saves only bytes that differ from the
 * EEPROM, so an ISO put back before the save costs no EEPROM write.
 *
 * The ISO. All values are in 1/8 stops, and the camera's own exposure is
 *   Tv = b + ISO - Av - 56 - compensation
 * (b: metered brightness), so
 *   ISO = Tv - b + Av + 56 + compensation, up to a full stop,
 * in Av with the slowest Tv and the user's Av, in Tv with the user's Tv and
 * the lens's widest Av. In P and A-DEP the camera picks both, by rules we
 * don't know, so there the camera's own choice is corrected instead:
 *   ISO = ISO in use + slowest Tv - Tv in use, up to a full stop.
 * Its Tv never moves more than the ISO does, so an ISO lowered like this
 * stays high enough, and it settles instead of going back and forth. One
 * raised like this may need another visit if the aperture closes as well.
 *
 * Built for size. No division, memcpy or 64-bit arithmetic: the add-on has
 * no C library. Nothing here blocks Canon's message handler.
 */

#include "headers.h"
#include "autoiso.h"

extern int SendToIntercomBuf(int id, int len, const void *buf);
extern time_t time(time_t *t);          /* camera clock, seconds */

typedef unsigned int   u32;
typedef unsigned short u16;
typedef unsigned char  u8;

/* Limits */
#define ISO_MIN         0x48            /* ISO 100 */
#define CROP_X5         8               /* 5 x the crop factor 1.6; 5 = 1/focal length */

/* Times; ticks are 10 ms */
#define START_TICKS     200             /* nothing in the first 2 s awake */
#define FIRST_DELAY     50              /* ms */
#define VISIT_PERIOD    25              /* ticks from visit to visit, half-press held */
#define IDLE_PERIOD     100             /* the same, released but AE lock on */
#define SHOT_QUIET      100             /* ticks */
#define SHOT_MAX        3500            /* ticks: longest shot if 0x84 never comes */
#define LOCK_S          5               /* the metering timer is about 4 s */
#define POLL            20              /* ms */
#define IDLE_POLL       50
#define OPEN_WAIT       2000
#define ANSWER_WAIT     500
#define CLOSE_FAST      10              /* C9s before slowing down */
#define CLOSE_SLOW      1000
#define MAX_RETRIES     3               /* to put the user's ISO back after a fault */

/* Messages */
#define MSG_ISO         0x0B            /* the ISO was changed by hand */
#define MSG_PRESS       0x80            /* half-press or * */
#define MSG_SHOT_BEGIN  0x82            /* once per burst */
#define MSG_SHOT_END    0x84
#define MON_OPEN        0xC8
#define MON_CLOSE       0xC9
#define MON_READ        0xCA
#define MON_WRITE       0xCB
#define MON_LAST        0xCC
#define READ_BYTES      16
#define READ_REPLY      30              /* [len][id][BE32 status][BE32 n][16 data][BE32 ~sum] */

/* MPU RAM. The frame is the monitor loop's stack frame. */
#define FRAME_CMD       0xFFFF849C      /* [len][id][2 unused][space][address][n] */
#define FRAME_ID        0xFFFF849D      /* the byte the loop tests */
#define FRAME_RA        0xFFFF84F8      /* return address at +8 */
#define LOOP_RA         0x00035040
#define MPU_SWITCHES    0xFFFFB540
#define SW_HALF         0x80
#define SW_AEL          0x20            /* the * button */
#define MPU_AE          0xFFFFB598      /* Tv, Av, +3 the lens's widest Av, +5 ISO in use */
#define MPU_FOCAL       0xFFFFB5B8      /* +8 focal length in mm, 16-bit LE */
#define MPU_BRIGHT      0xFFFFB5E8      /* +3 b */
#define MPU_SETTINGS    0xFFFFB700      /* +6 the ISO setting */
#define MPU_ISO         0xFFFFB706

#define TV_1S           56
#define AE_OFFSET       56

/* cameraMode, see main.c */
#ifndef CAMERA_MODE                     /* the host test has its own */
#define CAMERA_MODE     ((volatile int *)0x142B8)
#endif
#define CM_AEMODE       (CAMERA_MODE[0x00 / 4])
#define CM_TV           (CAMERA_MODE[0x1C / 4])
#define CM_AVCOMP       (CAMERA_MODE[0x24 / 4])
#define CM_ISO          (CAMERA_MODE[0x28 / 4])
#define CM_CF_AEL       (CAMERA_MODE[0xB0 / 4])     /* C.Fn 4 */
#define AE_MODE_P       0
#define AE_MODE_TV      1
#define AE_MODE_AV      2
#define AE_MODE_ADEP    5
#define TV_MIN          0x10            /* 30 s */
#define TV_MAX          0x98            /* 1/4000 */
#define OWN_ISO_MAX     0x70            /* ISO 3200 is 0x6F; 0x70 to be safe */

volatile int autoiso_max;
static const u8 max_codes[] = { 0, 0x58, 0x60, 0x68, 0x6F };
#define MAX_CODES ((int)sizeof(max_codes))

/* Set by the message handler */
static volatile int pressed;            /* a new 0x80 */
static volatile int shooting;           /* between 0x82 and 0x84 */
static volatile int shot_seen;          /* a 0x82 since the last visit */
static volatile u32 shot_tick;          /* of the last 0x82 or 0x84 */
static volatile int own_iso;            /* the user's */
static volatile int waiting;            /* id of the answer waited for, or 0 */
static volatile int got;
static volatile int reply_len;
static u8           reply[READ_REPLY];

/* The task's own */
static int          changed;            /* the user's ISO has to be put back */
static int          ours, ours_before;  /* the last two ISOs written */
static int          locked;             /* AE lock */
static time_t       lock_time;          /* when a button was last seen held */
static int          last_iso;           /* in use at the last visit, 0 = none */
static int          frame_known;        /* the return address was checked */

static const u8 zero[4];

static int max_index(int code) {
	int i;

	for (i = MAX_CODES - 1; i > 0; i--)
		if (max_codes[i] == code)
			break;
	return i;
}

void autoiso_set_max(int code) {
	autoiso_max = max_codes[max_index(code)];
}

void autoiso_step(int up) {
	int i = max_index(autoiso_max);

	if (up && i < MAX_CODES - 1)
		i++;
	else if (!up && i > 0)
		i--;
	autoiso_max = max_codes[i];
}

int autoiso_on_message(const char *msg) {
	const u8 *m = (const u8 *)msg;
	int i;

	switch (m[1]) {
	case MSG_ISO:
		own_iso = m[2];
		break;
	case MSG_PRESS:
		pressed = 1;
		break;
	case MSG_SHOT_BEGIN:
		shot_tick = tickGet();
		shooting  = 1;
		shot_seen = 1;
		break;
	case MSG_SHOT_END:
		shot_tick = tickGet();
		shooting  = 0;
		break;
	}
	if (m[1] < MON_OPEN || m[1] > MON_LAST)
		return 0;
	if (m[1] == waiting && !got) {
		for (i = 0; i < m[0] && i < READ_REPLY; i++)
			reply[i] = m[i];
		reply_len = m[0];
		__asm__ __volatile__("" ::: "memory");   /* the answer before the flag */
		got = 1;
	}
	return 1;
}

static u32 since(u32 tick) {
	return (u32)tickGet() - tick;
}

static int shot_running(void) {
	if (shooting && since(shot_tick) >= SHOT_MAX)
		shooting = 0;
	return shooting;
}

/* Send a command and wait for its answer. An open waits on while a shot
 * runs: the MPU answers after it. */
static int exchange(int cmd, const u8 *arg, int len, int max_ms) {
	int ms;

	got       = 0;
	reply_len = 0;
	waiting   = cmd;
	SendToIntercomBuf(cmd, len, arg);
	for (ms = 0; !got && ms < max_ms; ms += 10) {
		if (cmd == MON_OPEN && shot_running())
			max_ms = ms + OPEN_WAIT;
		SleepTask(10);
	}
	waiting = 0;
	return got;
}

static void put_be32(u8 *p, u32 v) {
	p[0] = (u8)(v >> 24);
	p[1] = (u8)(v >> 16);
	p[2] = (u8)(v >> 8);
	p[3] = (u8)v;
}

static u32 get_be32(const u8 *p) {
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static u32 get_le32(const u8 *p) {
	return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
}

static int status_ok(void) {
	return reply_len >= 6 && get_be32(reply + 2) == 0;
}

/* 16 bytes of MPU memory, valid until the next command; 0 if it failed. */
static const u8 *mpu_read(u32 addr) {
	u8 p[12];
	u32 sum = 0;
	int i;

	put_be32(p, 1);
	put_be32(p + 4, addr);
	put_be32(p + 8, READ_BYTES);
	if (!exchange(MON_READ, p, 12, ANSWER_WAIT) || reply_len != READ_REPLY || !status_ok())
		return 0;
	for (i = 0; i < READ_BYTES; i++)
		sum += reply[10 + i];
	if (get_be32(reply + 6) != READ_BYTES || get_be32(reply + 10 + READ_BYTES) != ~sum)
		return 0;
	return reply + 10;
}

/* Write one byte of MPU memory. */
static int mpu_write(u32 addr, u8 value) {
	u8 p[17];

	put_be32(p, 1);
	put_be32(p + 4, addr);
	put_be32(p + 8, 1);
	p[12] = value;
	put_be32(p + 13, ~(u32)value);
	return exchange(MON_WRITE, p, 17, ANSWER_WAIT) && status_ok();
}

/* The slowest shutter speed for a focal length, as a Tv code. */
static int slowest_tv(u32 mm) {
	static const u16 pow8[8] = { 256, 279, 304, 332, 362, 395, 431, 470 };  /* 256 * 2^(k/8) */
	int k;

	for (k = 0; k < 8 * 12; k++)
		if (((u32)pow8[k & 7] << (k >> 3)) * 5 >= (mm << 8) * CROP_X5)
			break;
	return TV_1S + k;
}

/* The AE's values in the MPU */
typedef struct {
	int tv, av, widest, iso, b;
	u32 mm;
} ae_t;

static int near(int a, int b) {
	return a - b <= 4 && b - a <= 4;
}

/* Does the Tv belong to the ISO? Right after an ISO change the new ISO can be
 * there before the new Tv. Then they don't fit b; but in a contrasty scene (a
 * bare lamp) or at the ends of the shutter range they never do, so an ISO
 * that was there at the last visit is trusted as well. */
static int settled(const ae_t *a, int comp) {
	return a->iso == last_iso || near(a->tv + a->av + AE_OFFSET - a->iso + comp, a->b);
}

/* The ISO to set, or 0 for no change now. */
static int wanted_iso(int mode, const ae_t *a, int comp, int max) {
	int iso, tv = CM_TV;

	if (!a->b)                              /* no metering yet */
		return 0;
	if (mode == AE_MODE_TV) {
		if (!a->widest || tv < TV_MIN || tv > TV_MAX)
			return 0;
		iso = tv - a->b + a->widest + AE_OFFSET + comp;
	} else {
		if (!a->mm)                         /* a lens without electronics */
			return 0;
		if (mode == AE_MODE_AV)
			iso = slowest_tv(a->mm) - a->b + a->av + AE_OFFSET + comp;
		else if (settled(a, comp))
			iso = a->iso + slowest_tv(a->mm) - a->tv;
		else
			return 0;
	}
	if (iso <= ISO_MIN)
		return ISO_MIN;
	iso = (iso + 7) & ~7;                   /* full stops are multiples of 8 */
	return iso > max ? max : iso;
}

static int mode_ok(int mode) {
	return mode == AE_MODE_P || mode == AE_MODE_TV || mode == AE_MODE_AV || mode == AE_MODE_ADEP;
}

/* Keep track of AE lock. now: the switches. */
static void see_lock(int now) {
	if (locked && (long)(time(0) - lock_time) >= LOCK_S)
		locked = 0;
	if ((now & SW_AEL) && CM_CF_AEL == 0)
		locked = 1;
	if (now & (SW_AEL | SW_HALF))
		lock_time = time(0);
}

/* What to do after a visit */
enum { GO_ON, IDLE, FINISHED, FAULT };

/* The user's ISO back in, if the MPU still has one of ours. */
static int put_back(void) {
	const u8 *d = mpu_read(MPU_SETTINGS);

	if (!d)
		return FAULT;
	if (d[6] != own_iso) {
		if (d[6] != ours && d[6] != ours_before)
			return FINISHED;                /* another mode's ISO: try at the next press */
		if (!mpu_write(MPU_ISO, (u8)own_iso))
			return FAULT;
	}
	changed = 0;
	return FINISHED;
}

/* The monitor is open and its stack is as expected: set the ISO if needed. */
static int auto_iso(int first) {
	const u8 *d;
	ae_t a;
	int now, iso, max = autoiso_max, mode = CM_AEMODE;

	if (!(d = mpu_read(MPU_SWITCHES)))      /* first: a tap on * is short */
		return FAULT;
	now = d[0];
	see_lock(now);
	if (locked) {
		if (now & (SW_AEL | SW_HALF))
			return GO_ON;
		return changed ? IDLE : FINISHED;
	}

	if (!max || !mode_ok(mode) || !(now & SW_HALF)) {
		if (changed)
			return put_back();
		return first ? GO_ON : FINISHED;    /* so early the switch may not show yet */
	}

	if (!(d = mpu_read(MPU_AE)))
		return FAULT;
	a.tv     = d[0];
	a.av     = d[1];
	a.widest = d[3];
	a.iso    = d[5];
	if (!(d = mpu_read(MPU_FOCAL)))
		return FAULT;
	a.mm = (u32)d[9] << 8 | d[8];
	if (!(d = mpu_read(MPU_BRIGHT)))
		return FAULT;
	a.b = d[3];

	iso = wanted_iso(mode, &a, (signed char)CM_AVCOMP, max);
	last_iso = a.iso;
	if (!iso || iso == a.iso)
		return GO_ON;
	if (!changed) {
		own_iso = CM_ISO;
		if (own_iso < ISO_MIN || own_iso > OWN_ISO_MAX)
			return GO_ON;                   /* couldn't be put back */
		changed = 1;
		ours    = iso;
	}
	ours_before = ours;
	ours        = iso;
	return mpu_write(MPU_ISO, (u8)iso) ? GO_ON : FAULT;
}

/* Open the monitor, do the work, and leave by the write. Sets *result; 0 if
 * the monitor may still be open. */
static int visit_monitor(int first, int *result) {
	const u8 *d;

	if (!exchange(MON_OPEN, zero, 4, OPEN_WAIT) || !status_ok())
		return 0;

	/* The loop's copy of this very command has to be where it's expected */
	d = mpu_read(FRAME_CMD);
	if (!d || d[1] != MON_READ || get_le32(d + 4) != 1 || get_le32(d + 8) != FRAME_CMD ||
	    get_le32(d + 12) != READ_BYTES)
		return 0;
	if (!frame_known) {                     /* once per half-press */
		d = mpu_read(FRAME_RA);
		if (!d || get_le32(d + 8) != LOOP_RA)
			return 0;
		frame_known = 1;
	}

	*result = auto_iso(first);
	return mpu_write(FRAME_ID, MON_CLOSE);
}

static int visit(int first) {
	int tries, result = FAULT;

	if (shot_seen) {                        /* a shot ends the AE lock, unless * is held */
		shot_seen = 0;
		locked = 0;
	}
	if (visit_monitor(first, &result))
		return result;

	frame_known = 0;
	for (tries = 1; !exchange(MON_CLOSE, zero, 4, ANSWER_WAIT); tries++)
		if (tries >= CLOSE_FAST)
			SleepTask(CLOSE_SLOW);
	return FAULT;
}

/* Visits from a half-press until it's released and the user's ISO is back. */
static void visits(void) {
	int r, period, first = 1, retries = 0;
	u32 start;

	frame_known = 0;
	last_iso    = 0;
	for (;;) {
		while (shot_running() || (shot_seen && since(shot_tick) < SHOT_QUIET))
			SleepTask(IDLE_POLL);
		start = tickGet();
		r = visit(first);
		first = 0;
		if (r == FINISHED)
			return;
		period = r == GO_ON ? VISIT_PERIOD : IDLE_PERIOD;
		if (r != FAULT)
			retries = 0;
		else if (!changed || retries++ >= MAX_RETRIES)
			return;
		while (since(start) < (u32)period) {
			if (pressed)                    /* start again */
				return;
			SleepTask(POLL);
		}
	}
}

static void autoiso_task(void) {
	for (;;) {
		while (!pressed)
			SleepTask(POLL);
		do {                                /* FIRST_DELAY after the last 0x80 */
			pressed = 0;
			SleepTask(FIRST_DELAY);
		} while (pressed);
		if ((autoiso_max || changed) && (u32)tickGet() >= START_TICKS)
			visits();
	}
}

void autoiso_init(void) {
	autoiso_max = 0;                    /* the menu task reads the settings later */
	pressed   = 0;
	shooting  = 0;
	shot_seen = 0;
	waiting   = 0;
	got       = 0;
	changed   = 0;
	locked    = 0;
	CreateTask("AutoIsoTask", 0x1E, 0x1000, autoiso_task, 0);
}
