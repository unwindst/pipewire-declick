/* pw-declick: smooths abrupt breaks in PipeWire audio (pause, seek, track change, volume step).
 * A "smart" filter is created in front of every audio output (ALSA, Bluetooth) and in front of EasyEffects;
 * WirePlumber puts it into the signal path by itself. It exists only while that output is present and is stereo.
 * In front of EasyEffects 8.2.9 and newer it is placed by the WirePlumber rule linking/declick.lua. */
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define RATE 48000              /* used if PipeWire did not report its rate; the times below are given for it */
#define CH   2
#define GAP  32                 /* this many zeros in a row count as a break */
#define FADE 14400              /* points in the volume curve: a multiple of every length below, otherwise the volume goes in steps and whistles */
#define MAXF 24
#define EE_SINK "easyeffects_sink"

#define HIST 16384              /* power of two: how much past audio is kept */
#define XF   480                /* 10 ms: crossfade from concealed audio back to the real one */
#define TAIL 2400               /* 50 ms: fade-out, long enough to keep bass from thumping */
#define RISE 1440               /* 30 ms: fade-in */
#ifndef RISE_SHORT
#define RISE_SHORT 48           /* 1 ms: fade-in for a natural start of a sound */
#endif
#ifndef RISE_TICK
#define RISE_TICK 144           /* 3 ms: for a short sound that starts in the middle of a wave */
#endif
#define STEP 960                /* 20 ms: smoothing of a volume step */
#ifndef FITN
#define FITN 128                /* samples examined after a block boundary; the first ORD of them depend on the old audio */
#endif
#define SHORT 32                /* nothing is examined in blocks shorter than this */
#ifndef BENT
#define BENT 2.0f               /* how many times sharper than usual the bend at a boundary has to be, for blocks shorter than FITN */
#endif
#ifndef SPLICE
#define SPLICE 60.0             /* error this many times above normal means it is not a level change */
#define JUMP 400.0              /* and how sharp the boundary itself has to be */
#define PEAK 35.0               /* the same against the largest error of the last 30 ms */
#endif
#ifndef LLR
#define LLR 20.0                /* confidence threshold */
#endif
#ifndef APART
#define APART 100.0             /* the same for a change of the balance between the channels */
#define CLOSE 10.0              /* and how many times above normal the error may stay */
#endif
#define LOUD 1.26f              /* +2 dB: how much louder than the sound itself a tail or a correction may be */
#define LOOK 64                 /* how many samples of a starting sound are examined */
#ifndef EDGE
#define EDGE 2.5f               /* how many times steeper than the following sound the edge of a cut-in is */
#endif
#define PGAP 960                /* 20 ms: silence shorter than this may be a gap between pulses and not a break */
#define PULSES 4                /* after this many such gaps, each within PMEM of the previous one, they are left alone */
#define PMEM 12000              /* 0.25 s */
#define PERIOD 600              /* 12.5 ms: breaks do not follow each other faster than this, program buffers are longer */
#define MAXN 8192
#define STALL 500000000LL       /* 0.5 s without a call: the graph was stopped (the longest block is 0.34 s) */
#define FIRST 3                 /* in blocks: EasyEffects loses this much when it runs for the first time */
#define JOIN (RATE / 50)        /* 20 ms: this long after its last link the effects of EasyEffects let sound through */
#define LONG (RATE / 5)         /* 0.2 s: this long that link is waited for */

struct chan {
	int silent, out, in, step;      /* positions within the fade-out, the fade-in and the volume smoothing */
	int rise;                       /* length of the current fade-in */
	int speed;                      /* how many times faster than normal the volume smoothing runs */
	int wait;                       /* how long to stay silent before the fade-in while the chain wakes up */
	int len, gap;                   /* length of the current or the last sound, length of the silence after it */
	int inside, torn;               /* did that silence begin inside a block, did it cut a wave */
	int calm;                       /* time since the sound last collapsed in the middle of a block */
	int pulses, since;              /* short gaps in a row that look like a part of the sound, time since the last one */
	uint32_t hpos;
	float gain;                     /* level correction at the start of the smoothing */
	uint32_t rpos, rlen;            /* raw: original audio without corrections; rlen: how much of it is contiguous */
	float hist[HIST], tail[TAIL], raw[HIST];
};
struct filter {
	struct pw_stream *cap, *play;
	struct spa_hook lcap, lplay;
	struct chan ch[CH];
	char target[600], node[512];
	float tmp[CH][MAXN], cont[CH][XF];      /* cont: continuation of the concealed audio, for the crossfade to the real one */
	int plc;                        /* the previous block was concealed */
	int64_t last;                   /* time of the previous call, ns */
	int awake, sound;               /* keeping the chain awake after a pause */
	int hold;                       /* EasyEffects: its effects are not always connected, so the sound waits for them */
	uint32_t sink;                  /* the id of the output itself */
	uint32_t driver, led;           /* the node that drives the graph: as PipeWire reported it, as seen by the last block */
	uint32_t wired, base;           /* links made from the output so far; how many of them mean nothing new */
	int late;                       /* EasyEffects is connecting its effects: how many samples to stay silent yet */
	int closing;                    /* we are removing it ourselves: a disconnect is not an error */
	int broken;                     /* the stream reported an error: remove this filter, the others go on */
	uint32_t calls, busy, stuck;    /* for the watchdog: calls so far, the one in progress, the one seen last time */
	struct spa_source *ev, *timer;
	/* events for the log: written by the audio thread, read by the main loop */
	uint32_t nlost, nend, nstall, nsplice, nstep, size;
	uint32_t seen[5];               /* what has already been logged */
	int waiting;                    /* a log line is already scheduled */
	struct spa_source *note, *nwait;
};
static struct pw_main_loop *loop;
static uint32_t rate = RATE;
static float curve[FADE + 1];   /* 1 -> 0 */

static void chan_reset(struct chan *c) { memset(c, 0, sizeof(*c)); c->silent = 1; c->out = TAIL; c->in = c->rise = RISE; c->step = STEP; c->calm = PMEM; }

/* Continues the sound by linear prediction (Burg's method): the wave goes on with the same
 * slope and pitch, so a bass note that gets cut off is not heard as a thump. */
#define ORD  48
#define BN   1536
#define OWN  120                /* 2.5 ms: the beginning of a tail that each channel has of its own */
#define OWNBN 512               /* a shorter history is as good for it and takes a third of the time */
#ifndef LEAST
#define LEAST 300               /* this much sound is already enough to look for a volume step */
#endif
static __thread double lpc[ORD + 1], worst;       /* worst: the largest prediction error, squared */
/* Sum of products. Four partial sums: a single one makes the processor wait for every addition. */
static double dot(const double *x, const double *y, int n)
{
	double s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	int i;
	for (i = 0; i + 4 <= n; i += 4) {
		s0 += x[i] * y[i]; s1 += x[i + 1] * y[i + 1];
		s2 += x[i + 2] * y[i + 2]; s3 += x[i + 3] * y[i + 3];
	}
	for (; i < n; i++) s0 += x[i] * y[i];
	return (s0 + s2) + (s1 + s3);
}
/* Model of the sound from its last n samples (at most BN), shared by all channels passed in: the left and right tails then decay
 * alike and the sound does not drift to one side. A louder channel weighs more. Returns the typical prediction error. */
static float model(const float *const *ring, const uint32_t *pos, int nch, int n)
{
	static __thread double f[CH][BN], b[CH][BN], s[ORD + 1];
	double *a = lpc;
	double den = 0;
	int i, k, m, c;                 /* the backward error of sample i is b[i - m]: this way both are updated in place */

	for (c = 0; c < nch; c++)
		for (i = 0; i < n; i++) f[c][i] = b[c][i] = ring[c][(pos[c] - n + i) & (HIST - 1)];
	memset(a, 0, sizeof(lpc));
	a[0] = 1.0;
	for (c = 0; c < nch; c++) {
		for (i = 0; i < n; i++) den += 2.0 * f[c][i] * f[c][i];
		den -= f[c][0] * f[c][0] + b[c][n - 1] * b[c][n - 1];
	}
	for (m = 0; m < ORD && den > 1e-9; m++) {
		double num = 0, mu;
		for (c = 0; c < nch; c++) num += dot(f[c] + m + 1, b[c], n - m - 1);
		mu = -2.0 * num / den;
		if (mu > 0.99999) mu = 0.99999;
		if (mu < -0.99999) mu = -0.99999;
		for (k = 0; k <= m + 1; k++) s[k] = a[k] + mu * a[m + 1 - k];
		memcpy(a, s, (m + 2) * sizeof(double));
		den = (1.0 - mu * mu) * den;
		for (c = 0; c < nch; c++) {
			double *restrict p = f[c] + m + 1, *restrict q = b[c];
			for (i = 0; i < n - m - 1; i++) {
				double t1 = p[i], t2 = q[i];
				p[i] = t1 + mu * t2;
				q[i] = t2 + mu * t1;
			}
			den = den - p[0] * p[0] - q[n - m - 2] * q[n - m - 2];
		}
	}
	worst = 0;
	for (c = 0; c < nch; c++) for (i = ORD + 8; i < n; i++) worst = fmax(worst, f[c][i] * f[c][i]);
	return sqrtf((float)(den > 0 ? den : 0) / (2 * nch * (n - ORD)));
}
/* Continues the sound of a channel using the model just found */
static void extend(struct chan *c, int n)
{
	static __thread double h[ORD + TAIL];
	double a[ORD], x0;
	int i;
	for (i = 0; i < ORD; i++) { a[i] = lpc[ORD - i]; h[i] = c->hist[(c->hpos - ORD + i) & (HIST - 1)]; }
	for (i = 0; i < n; i++) {
		x0 = -dot(a, h + i, ORD);
		if (!(fabs(x0) < 1e3)) x0 = 0;  /* only against garbage: the sound may be louder than 1, make_tails sees to the level */
		h[ORD + i] = x0;
		c->tail[i] = x0;
	}
}
/* Builds tails for the channels marked in cut */
static void make_tails(struct chan *ch, const int *cut, int nch)
{
	const float *ring[CH];
	uint32_t pos[CH];
	int i, k, m = 0;
	float peak, slope = 0;
	for (k = 0; k < nch; k++)       /* a channel cut slightly earlier takes part too */
		if (cut[k] || (ch[k].silent && ch[k].out < GAP)) { ring[m] = ch[k].hist; pos[m++] = ch[k].hpos; }
	model(ring, pos, m, BN);
	for (k = 0; k < nch; k++) if (cut[k]) extend(&ch[k], TAIL);
	/* If left and right play different things, the shared model misses the end of the wave in one of them, and that ear
	 * hears a click. So each channel begins with a continuation of its own and slides into the shared one. */
	for (k = 0; m > 1 && k < nch; k++) {
		float shared[OWN];
		if (!cut[k]) continue;
		memcpy(shared, ch[k].tail, sizeof(shared));
		model((const float *[]){ ch[k].hist }, &ch[k].hpos, 1, OWNBN);
		extend(&ch[k], OWN);
		for (i = 0; i < OWN; i++) ch[k].tail[i] = shared[i] + (ch[k].tail[i] - shared[i]) * curve[i * FADE / OWN];
	}
	/* The continued wave sometimes swells above the sound itself, and with short pulses separated by zeros it does so
	 * many times over. Fade it faster then, both channels alike. */
	for (k = 0; k < nch; k++) {
		if (!cut[k]) continue;
		for (peak = 1e-4f, i = 1; i <= BN; i++) peak = fmaxf(peak, fabsf(ch[k].raw[(ch[k].rpos - i) & (HIST - 1)]));
		for (i = 0; i < TAIL; i++) {
			float over = fabsf(ch[k].tail[i]) * curve[i * FADE / TAIL] / (LOUD * peak);
			if (over > 1.0f) slope = fmaxf(slope, logf(over) / SPA_MAX(i, 4));
		}
	}
	if (slope > 0) for (k = 0; k < nch; k++)
		if (cut[k]) for (i = 0; i < TAIL; i++) ch[k].tail[i] *= expf(-slope * i);
}

/* Volume step: from the start of a block the whole sound is multiplied by a new factor. Find that factor and glide
 * from the old level to the new one in 20 ms. The factor is a maximum likelihood estimate on the whitened
 * sound (the prediction error), over both channels at once. */
static float step_gain(const struct chan *c) { return c->step < STEP ? 1.0f + (c->gain - 1.0f) * curve[c->step * FADE / STEP] : 1.0f; }
/* The correction continues the old sound and must not make the new one louder than everything around it. */
static int too_loud(const struct chan *c, const float *x, uint32_t n, float gain, uint32_t speed)
{
	uint32_t i;
	float around = 0, after = 0;
	for (i = 1; i <= BN; i++) around = fmaxf(around, fabsf(c->hist[(c->hpos - i) & (HIST - 1)]));
	for (i = 0; i < n && i < STEP; i++) {
		around = fmaxf(around, fabsf(x[i]));
		after = fmaxf(after, fabsf(x[i]) * (1.0f + (gain - 1.0f) * (i * speed < STEP ? curve[i * speed * FADE / STEP] : 0.0f)));
	}
	return after > LOUD * around;
}
/* How badly the factor u explains the start of a block in one channel (minus log likelihood) */
static double fit(double a, double b, double q, double u, uint32_t len) { return len * (0.5 * log(a * u * u + 2 * b * u + q + 1e-9) - log(u)); }
/* With blocks shorter than FITN there are too many boundaries to examine them all: look only at those where the sound is
 * bent more sharply than usual. Not for longer blocks: small steps of a slider would be missed. */
static float bend(float a, float b, float c, float d) { return fabsf(a - 3 * b + 3 * c - d); }
static int suspicious(const struct chan *ch, const float *const *src, uint32_t nch)
{
	uint32_t i, j;
	for (j = 0; j < nch; j++) {
		const struct chan *c = &ch[j];
		float usual = 0;
		if (!src[j] || c->silent || c->rlen < LEAST) continue;
#define PAST(k) c->raw[(c->rpos - (k)) & (HIST - 1)]
		for (i = 1; i <= 64; i++) usual += bend(PAST(i), PAST(i + 1), PAST(i + 2), PAST(i + 3)) / 64;
		if (bend(src[j][0], PAST(1), PAST(2), PAST(3)) > BENT * usual) return 1;
#undef PAST
	}
	return 0;
}
int trig, splices;
/* returns 0: nothing, 1: volume step, 2: splice */
static int check_step(struct chan *ch, const float *const *src, uint32_t nch, uint32_t n)
{
	uint32_t i, k, j;
	int level, speed = 1, torn = 0;
	double own[CH], by[CH];         /* the factor of each channel */
	double A = 0, B = 0, C = 0, N = 0, u, gain, a[CH], b[CH], q[CH], left = 0, better = 0, moved = 0, need;
	uint32_t len = SPA_MIN(n, (uint32_t)FITN);
	if (n < SHORT || (n < FITN && !suspicious(ch, src, nch))) return 0;
	for (j = 0; j < nch; j++) {
		struct chan *c = &ch[j];
		const float *x = src[j];
		double v, sd, e = 0;
		a[j] = b[j] = q[j] = 0;
		if (!x || c->silent || c->rlen < LEAST) continue;
		/* compare with the original audio, not the corrected one: otherwise frequent steps throw the estimate off */
		sd = model((const float *[]){ c->raw }, &c->rpos, 1, c->rlen);
		v = sd * sd + 1e-10;
		float m = 0;
		for (i = 0; i < len; i++) {
			double al = 0, be = 0;
			for (k = 0; k <= ORD; k++) {
				if (k <= i) al += lpc[k] * x[i - k];
				else be += lpc[k] * c->raw[(c->rpos + i - k) & (HIST - 1)];
			}
			a[j] += al * al / v; b[j] += al * be / v; q[j] += be * be / v;
			if (i == 0) e = al + be;
		}
		A += a[j]; B += b[j]; C += q[j];
		N += len;
		for (i = 3; i < len; i++) m = fmaxf(m, fabsf(x[i] - 3 * x[i - 1] + 3 * x[i - 2] - x[i - 3]));
		/* a tear: the first sample is sharper than everything before it and everything after it */
		torn |= e * e > JUMP * v && e * e > PEAK * worst && fabs(e) > m;
	}
	if (!(A > 0) || !(C > 0)) return 0;
	/* What the new audio must be multiplied by to continue the old one. The level of the error itself is treated as
	 * unknown: a decaying drum hit then does not look like a level change, only the break at the boundary matters. */
	u = B < 0 ? -C / B : 0;
	level = u > 0.05 && u < 20 && A * u * u + 2 * B * u + C <= SPLICE * N;
	/* how much more likely "the level changed" is than "it did not" */
	gain = level ? N * (log(u) - 0.5 * log((A * u * u + 2 * B * u + C + 1e-9) / (A + 2 * B + C + 1e-9))) : 0;
	/* The balance was moved: each channel has a factor of its own, 1 if it did not change. A common factor would make a
	 * jump in the channel that was left alone. Such changes are rare: if a common factor explains nothing, the proof has
	 * to be much stronger. */
	need = gain >= LLR && fabs(u - 1) >= 0.003 ? LLR : APART;
	for (j = 0; j < nch; j++) {
		by[j] = u; own[j] = 1;
		if (!(a[j] > 0) || !(q[j] > 0)) continue;
		double w = b[j] < 0 ? -q[j] / b[j] : 1, same = fit(a[j], b[j], q[j], 1, len);
		if (w > 0.05 && w < 20 && same - fit(a[j], b[j], q[j], w, len) >= need) own[j] = w;
		moved = fmax(moved, fabs(own[j] - 1));
		left += a[j] * own[j] * own[j] + 2 * b[j] * own[j] + q[j];
		better += (u > 0 ? fmin(same, fit(a[j], b[j], q[j], u, len)) : same) - fit(a[j], b[j], q[j], own[j], len);
	}
	if (better >= need && moved >= 0.01 && left <= CLOSE * N) {
		for (j = 0; j < nch; j++) by[j] = own[j];
		level = 1;
	} else if (level && (!(gain >= LLR) || fabs(u - 1) < 0.003)) return 0;
	if (level) {
		/* A drum hit may come right after the volume was lowered: glide faster then (down to 2.5 ms), the boundary stays
		 * smooth. If it is still too loud, this is unrelated audio that happens to look like a volume step. */
		for (j = 0; j < nch && level; j++)
			while (!ch[j].silent && too_loud(&ch[j], src[j], n, step_gain(&ch[j]) * (float)by[j], speed))
				if ((speed *= 2) > 8) { level = 0; break; }
	}
	/* A level change does not explain the break, so it is a splice (a lost piece, a seek without silence).
	 * Leave the volume alone and crossfade from the continued old sound to the new one. */
	if (!level) {
		if (!torn) return 0;    /* a hit in the music, not a break */
		int cut[CH] = { 0 };
		splices++;
		for (j = 0; j < nch; j++) cut[j] = src[j] && !ch[j].silent && ch[j].in >= 0 && ch[j].rlen >= LEAST;
		make_tails(ch, cut, nch);
		for (j = 0; j < nch; j++) {
			struct chan *c = &ch[j];
			if (!cut[j]) continue;
			c->out = 0; c->in = 0; c->rise = STEP / 2; c->step = STEP; c->rlen = 0;
		}
		return 2;
	}
	trig++;
	for (j = 0; j < nch; j++) {
		struct chan *c = &ch[j];
		if (c->silent) continue;        /* otherwise the correction would wait for sound and amplify its start */
		c->gain = step_gain(c) * (float)by[j];
		c->step = 0; c->speed = speed;
		/* rescale the past to the new volume: for the next check it is as if there was no step */
		for (i = 1; i <= BN; i++) c->raw[(c->rpos - i) & (HIST - 1)] /= (float)by[j];
	}
	return 1;
}

/* Sound after silence: a cut-in in the middle of a wave, or a natural start (drum, key, beep)?
 * In a cut-in the first sample is much larger than the step between neighbouring samples. A natural start is
 * left almost untouched: a 30 ms fade-in would swallow a short sound completely. */
static int rise_len(const float *x, uint32_t n)
{
	uint32_t i;
	float m = 0;
	n = SPA_MIN(n, 32u);
	for (i = 1; i < n; i++) m = fmaxf(m, fabsf(x[i] - x[i - 1]));
	return n < 4 || !(fabsf(x[0]) <= 1.5f * m) ? RISE : RISE_SHORT;
}

/* Was the sound cut off mid-wave? The last sample before the zeros is well above the usual step between neighbours. */
static int cut_off(const struct chan *c)
{
	uint32_t i;
	float m = 0;
	if (c->rlen < 33) return 0;
	for (i = 1; i <= 32; i++) m = fmaxf(m, fabsf(c->raw[(c->rpos - i) & (HIST - 1)] - c->raw[(c->rpos - i - 1) & (HIST - 1)]));
	return fabsf(c->raw[(c->rpos - 1) & (HIST - 1)]) > 1.5f * m;
}

/* If the audio was resampled (44.1 -> 48 kHz), a cut-in is preceded by 20-40 samples of faint ringing.
 * The fade-in must not be spent on it: returns how many samples to skip until the real start. */
static float top_of(const float *x, uint32_t n) { uint32_t i; float p = 0; for (i = 0; i < n; i++) p = fmaxf(p, fabsf(x[i])); return p; }
static int ringing(const float *x, uint32_t n)
{
	uint32_t i;
	n = SPA_MIN(n, (uint32_t)LOOK);
	float p = 0.1f * top_of(x, n);
	for (i = 0; i < n && !(fabsf(x[i]) >= p); i++) ;
	return i < n ? (int)i : 0;
}
/* A cut-in after resampling: an edge a few samples long, much steeper than the sound behind it */
static int steep(const float *x, uint32_t at, uint32_t n)
{
	uint32_t i;
	float edge = 0, rest = 0;
	if (at < 1 || at + 38 > n) return 0;
	for (i = at; i < at + 38; i++) {
		float d = fabsf(x[i] - x[i - 1]);
		if (i < at + 5) edge = fmaxf(edge, d); else if (i > at + 6) rest = fmaxf(rest, d);
	}
	return edge > EDGE * rest;
}
/* A short sound cropped right at its beginning (a tick, a click, a drum) also starts in the middle of a wave, but it dies
 * away within 20 ms, or its loud part is still to come. A long fade-in would swallow it. Resumed music rarely does that,
 * and then it is a hit itself. Seen only if the block is long enough. */
#define DIES 2.0f
#define GROW 0.2f
static int short_sound(const float *x, uint32_t at, uint32_t n)
{
	if (at + 960 > n) return 0;
	return top_of(x + at, 240) > DIES * top_of(x + at + 720, 240) || top_of(x + at, 48) < GROW * top_of(x + at + 48, 432);
}
/* Starts the sound in channel k at sample i. If other channels start nearby, all share one start and the longest
 * fade-in: otherwise the first 30 ms are heard on one side only. */
static void begin(struct chan *ch, const float *const *src, int nch, int k, uint32_t i, uint32_t n)
{
	struct chan *c = &ch[k];
	int o, rise = RISE_SHORT, skip = LOOK;
	int hard = 0, tick = 0;
	uint32_t j;
	for (o = 0; o < nch; o++) {
		const float *x = src[o];
		int g;
		if (!x || (o != k && !ch[o].silent)) continue;
		for (j = i; j < n && j < i + GAP && x[j] == 0.0f; j++) ;
		if (j == n || j == i + GAP) continue;
		g = ringing(x + j, n - j);
		skip = SPA_MIN(skip, (int)(j - i) + g);
		if (rise_len(x + j, n - j) != RISE && !steep(x + j, g, n - j)) continue;
		if (short_sound(x + j, g, n - j)) tick = 1; else hard = 1;
	}
	if (hard) rise = RISE; else if (tick) rise = RISE_TICK;
	c->rise = c->wait ? RISE : rise;
	c->in = c->wait ? -c->wait : -skip;
	for (o = 0; o < nch; o++) {     /* another channel has just started or is still waiting: join it */
		const struct chan *d = &ch[o];
		if (o == k || d->silent || d->in >= GAP || d->rise < c->rise) continue;
		c->rise = d->rise;
		c->in = d->in - (o < k);
	}
	c->silent = 0;
}
/* Sound appeared at the very end of a block and is still very faint. It may be the ringing before a cut-in that is
 * not visible yet: decide in the next block, these 1-2 ms stay silent. */
static int too_early(const struct chan *ch, const float *const *src, int nch, uint32_t i, uint32_t n)
{
	int k;
	if (n < 2 * LOOK || i + LOOK <= n) return 0;
	for (k = 0; k < nch; k++)
		if (!ch[k].silent || (src[k] && !(top_of(src[k] + i, n - i) < 0.03f))) return 0;
	return 1;
}

/* The same at the end of a sound: after a resampled cut-off come 20-40 samples of faint ringing and only then zeros.
 * The tail has to start at the cut-off. Returns its position if there is one; *z: where the zeros begin (n: they do not). */
static uint32_t ring_out(const struct chan *ch, const float *const *src, int nch, uint32_t i, uint32_t n, uint32_t *z)
{
	uint32_t j, at = 0, run = 0;
	int k;
	for (*z = n; i < n && run < GAP; i++) {
		int quiet = 1;
		for (k = 0; k < nch; k++) quiet &= !src[k] || src[k][i] == 0.0f;
		if (!quiet) run = 0;
		else if (!run++) *z = i;
	}
	if (run < 8) { *z = n; return n; }
	for (k = 0; k < nch; k++) {     /* look back from the zeros: seen that way it is an ordinary start with ringing */
		float back[2 * LOOK];
		uint32_t g;
		if (!src[k] || ch[k].silent) continue;
		for (j = 0; j < 2 * LOOK; j++) back[j] = j < *z ? src[k][*z - 1 - j] : ch[k].raw[(ch[k].rpos + *z - 1 - j) & (HIST - 1)];
		g = ringing(back, 2 * LOOK);
		if (g < *z && steep(back, g, 2 * LOOK)) at = SPA_MAX(at, SPA_MIN(g + 24, *z));   /* there is ringing before the cut-off too */
	}
	return at ? *z - at : n;
}

/* Short pulses with exact zeros between them (simple synths, old games, the last bits of a 16-bit fade-out) are not
 * breaks. Smoothing every gap would distort the sound and overload the audio thread. A stream that runs dry also makes
 * short gaps. Those stay smoothed: one end of the gap lies on a block boundary, or the gap cuts a wave in the middle. */
static int pulsing(const struct chan *c) { return c->pulses >= PULSES && !c->wait; }
static void count_gap(struct chan *c, const float *x, uint32_t i, uint32_t n)
{
	if (!c->inside || i == 0 || c->gap >= PGAP) return;
	if (c->len + c->gap >= PERIOD && (c->torn || rise_len(x + i, n - i) == RISE)) return;
	c->pulses++; c->since = 0;
}

/* A glide lasts longer than a small block. If something loud starts in the middle of it (a drum hit right after the volume
 * was lowered), the correction has to be over by then: it belongs to the old sound. */
static void hurry(struct chan *ch, const float *const *src, int nch, uint32_t n)
{
	uint32_t i;
	int k, speed = 0;
	for (k = 0; k < nch; k++) {
		const struct chan *c = &ch[k];
		const float *x = src[k];
		float around = 0;
		if (!x || c->silent || c->step >= STEP || c->gain <= 1.0f) continue;
		for (i = 1; i <= BN; i++) around = fmaxf(around, fabsf(c->hist[(c->hpos - i) & (HIST - 1)]));
		for (i = 0; i < n; i++) around = fmaxf(around, fabsf(x[i]));
		for (i = 0; i < n && c->step + (int)i * c->speed < STEP; i++)
			if (fabsf(x[i]) * (1.0f + (c->gain - 1.0f) * curve[(c->step + i * c->speed) * FADE / STEP]) > LOUD * around) {
				speed = SPA_MAX(speed, i ? (STEP - c->step) / (int)i + 1 : 2 * STEP);
				break;
			}
	}
	for (k = 0; k < nch; k++) {
		if (speed > STEP && ch[k].step < STEP) ch[k].step = STEP;
		ch[k].speed = SPA_MAX(ch[k].speed, speed);
	}
}

/* On resume Spotify plays what is left of the old sound, cuts it in the middle of a wave and starts the new one almost
 * from silence. There are no exact zeros in between and the cut is not on a block boundary. Finds such a collapse: within
 * a few samples the level of all channels drops to a tenth and stays there. Returns the first quiet sample, or n.
 * If this is repeated all the time, it is a property of the sound. */
#define HOP 32
#define DROP 0.1f
static float at(const struct chan *c, const float *x, int i) { return i >= 0 ? x[i] : c->silent || -i > (int)c->rlen ? 0.0f : c->raw[(c->rpos + i) & (HIST - 1)]; }
static float level(const struct chan *ch, const float *const *src, int nch, int from, int to)
{
	float p = 0;
	for (int k = 0; k < nch; k++) for (int i = from; i < to; i++) p = fmaxf(p, fabsf(at(&ch[k], src[k], i)));
	return p;
}
static float leap(const struct chan *ch, const float *const *src, int nch, int i)
{
	float p = 0;
	for (int k = 0; k < nch; k++) p = fmaxf(p, fabsf(at(&ch[k], src[k], i + 2) - at(&ch[k], src[k], i - 1)));
	return p;
}
static uint32_t collapse(const struct chan *ch, const float *const *src, int nch, uint32_t n)
{
	int k, h, i, j, seen, m = (int)n;
	float before, d, best, usual, quiet, sharp;
	for (k = 0; k < nch; k++) if (!src[k] || pulsing(&ch[k]) || ch[k].calm < PMEM) return n;
	for (h = 0; h < m; h += HOP) {
		for (best = 0, i = j = h; i < h + HOP && i + 6 < m; i++) if ((d = leap(ch, src, nch, i)) > best) { best = d; j = i; }
		before = level(ch, src, nch, j - 2 * HOP, j);
		if (!(before > 1e-2f) || best < DROP * before) continue;
		/* the closer to the end of the block, the less of the quiet part is seen and the clearer the edge has to be */
		seen = SPA_MIN(m - j - 8, 2 * HOP);
		quiet = seen == 2 * HOP ? DROP : seen >= 8 ? 0.3f * DROP : 0.2f;
		sharp = seen >= 8 ? 1.5f : 4.0f;
		if (level(ch, src, nch, seen >= 8 ? j + 8 : j + 3, SPA_MIN(j + 8 + 2 * HOP, m)) > quiet * before) continue;
		/* a slow wave crossing zero gets there gradually, after a cut the sound is there at once (but for the ringing) */
		if (level(ch, src, nch, j + 3, j + 6) > (seen == 2 * HOP ? 0.15f : DROP) * before) continue;
		for (usual = 0, i = j - 2 * HOP; i < j - 8; i++) usual = fmaxf(usual, leap(ch, src, nch, i));
		/* a voice also goes quiet between its pulses, but comes back within a few ms. If the quiet lasts longer, it is a cut
		 * even if the edge is no sharper than the sound itself */
		if (m - j >= 248 && level(ch, src, nch, j + 8, SPA_MIN(j + 488, m)) <= 2 * DROP * before) sharp = 0.5f;
		if (best <= sharp * usual) continue;
		/* exact zeros behind it: an ordinary pause, run_all sees to it */
		if (level(ch, src, nch, SPA_MIN(j + (seen >= 32 ? 40 : 8), m - 1), SPA_MIN(j + 8 + 2 * HOP, m)) == 0.0f) return n;
		return j + 2;
	}
	return n;
}

/* Processes a block, all channels together. src[k] == NULL means no data: treated as silence */
static void run_all(struct chan *ch, const float *const *src, float *const *dst, int nch, uint32_t n)
{
	uint32_t i, run[CH] = { 0 };
	int k, early = 0;       /* decision for the rest of the block */
	uint32_t z, end = ring_out(ch, src, nch, 0, n, &z);
	for (k = 0; k < nch; k++) if (pulsing(&ch[k])) end = n;
	hurry(ch, src, nch, n);
	uint32_t fall = collapse(ch, src, nch, n), lead = SPA_MIN(fall, 24u);   /* resampling rings before the cut too */
	int mute = fall < n;    /* what is left of the old sound ends in this block: do not start it at all */
	for (k = 0; k < nch; k++) mute &= ch[k].silent;
	if (fall < n) for (splices++, k = 0; k < nch; k++) ch[k].calm = 0;
	for (i = 0; i < n; i++) {
		int cut[CH] = { 0 }, any = 0, near = 0;
		float in[CH];
		for (k = 0; k < nch; k++) {
			struct chan *c = &ch[k];
			const float *x = src[k];
			in[k] = x && isfinite(x[i]) && !(i >= end && i < z) && !(mute && i < fall + 8) ? x[i] : 0.0f;
			if (i == end && !c->silent) { any = cut[k] = 1; continue; }
			if (c->silent || in[k] != 0.0f || run[k]) continue;
			while (i + run[k] < n && run[k] < GAP && (!x || x[i + run[k]] == 0.0f)) run[k]++;
			if (run[k] >= GAP || (!x && run[k]) || (i + run[k] == n && (run[k] >= 8 || cut_off(c)))) { any = cut[k] = 1; run[k] = 0; }
		}
		/* One channel is cut at the very end of the block and the other is all zeros up to the end as well: a common cut */
		for (k = 0; k < nch; k++) near |= cut[k] || (ch[k].silent && ch[k].out < 8);
		for (k = 0; near && k < nch; k++)
			if (!ch[k].silent && !cut[k] && run[k] && i + run[k] == n) { any = cut[k] = 1; run[k] = 0; }
		if (fall < n && !mute && i == fall - lead) {    /* end the old sound smoothly, the new one rises meanwhile */
			int old[CH];
			for (k = 0; k < nch; k++) old[k] = !ch[k].silent && ch[k].in >= 0;
			make_tails(ch, old, nch);
			for (k = 0; k < nch; k++) if (old[k]) { ch[k].out = ch[k].in = 0; ch[k].rise = RISE; ch[k].step = STEP; ch[k].len = 0; }
		}
		if (fall < n && i == fall + 8) for (k = 0; k < nch; k++) ch[k].rlen = 0;        /* the history starts after the cut */
		for (any = 0, k = 0; k < nch; k++) {
			struct chan *c = &ch[k];
			if (!cut[k]) continue;
			c->silent = 1; c->step = STEP; c->gap = 0; c->inside = i > 0; c->torn = cut_off(c);
			if (pulsing(c)) { cut[k] = 0; c->out = TAIL; } else any = 1;
		}
		if (any) make_tails(ch, cut, nch);
		for (k = 0; k < nch; k++) {
			struct chan *c = &ch[k];
			float s = in[k], v;
			if (cut[k]) c->out = 0;
			if (c->pulses && c->since++ > PMEM) c->pulses = 0;
			if (c->calm < PMEM) c->calm++;
			if (c->silent && s != 0.0f) {
				if (pulsing(c)) { count_gap(c, src[k], i, n); c->silent = 0; c->in = c->rise; c->len = 0; }
				else {
					if (early <= 0) early = too_early(ch, src, nch, i, n);
					if (early) s = 0; else { count_gap(c, src[k], i, n); begin(ch, src, nch, k, i, n); c->len = 0; }
				}
			}
			if (!c->silent) { if (c->len < HIST) c->len++; } else if (c->gap < PGAP) c->gap++;
			v = c->silent ? 0.0f : s;
			if (c->silent) c->rlen = 0;
			else { c->raw[c->rpos++ & (HIST - 1)] = s; if (c->rlen < BN) c->rlen++; }
			/* old: weight of the tail. It fades under the new sound as that one rises: together they are no louder than each */
			float old = c->silent ? 1.0f : 0.0f;
			if (!c->silent && c->in < c->rise) { old = c->in < 0 ? 1.0f : curve[c->in * FADE / c->rise]; v *= 1.0f - old; c->in++; }
			if (!c->silent && c->step < STEP) { v *= step_gain(c); c->step += c->speed; }
			int keep = !c->silent || c->out < TAIL;
			if (c->out < TAIL) { v += old * c->tail[c->out] * curve[c->out * FADE / TAIL]; c->out++; }
			if (keep) c->hist[c->hpos++ & (HIST - 1)] = v;
			if (run[k]) run[k]--;
			dst[k][i] = v;
		}
	}
}

/* A block did not arrive: continue with a mirror image of what we have already output. Of the output, not the input:
 * the input may have a pause, a seek or an earlier loss nearby, and the mirror would repeat that break. */
static float mirror(const struct chan *c, uint32_t i)
{
	uint32_t len = c->len;
	/* the sound has just started: do not reach into the one before the pause, turn back */
	if (len >= 240 && i >= len) { i %= 2 * len; if (i >= len) i = 2 * len - 1 - i; }
	return c->hist[(c->hpos - 1 - i) & (HIST - 1)];
}
static void conceal(struct filter *f, const float **src, uint32_t n)
{
	uint32_t i, k;
	for (k = 0; k < CH; k++) {
		struct chan *c = &f->ch[k];
		int quiet = c->silent || c->in < 0;     /* the channel is silent or still muted: nothing to conceal */
		for (i = 0; i < n; i++) f->tmp[k][i] = quiet ? 0.0f : mirror(c, i);
		for (i = 0; i < XF; i++) f->cont[k][i] = quiet ? 0.0f : mirror(c, n + i);
		if (!quiet) { c->step = STEP; c->in = c->rise; c->out = TAIL; }        /* the mirror already contains all of this */
		src[k] = f->tmp[k];
	}
	f->plc = 1;
}
/* Real audio is back: crossfade to it */
static void resume(struct filter *f, const float **src, uint32_t n)
{
	uint32_t i, c, m = SPA_MIN(n, (uint32_t)XF);
	for (c = 0; c < CH; c++) {
		if (f->ch[c].silent) continue;  /* start after silence: run_all does the fade-in */
		if (src[c][0] == 0.0f && src[c][n / 2] == 0.0f && src[c][n - 1] == 0.0f) continue; /* pause: run_all does the fade-out */
		memcpy(f->tmp[c], src[c], n * sizeof(float));
		for (i = 0; i < m; i++) {
			float w = curve[i * FADE / m];
			f->tmp[c][i] = src[c][i] * (1.0f - w) + f->cont[c][i] * w;
		}
		src[c] = f->tmp[c];
	}
	f->plc = 0;
}

/* When a program pauses, PipeWire stops the whole chain at once, the output or EasyEffects included, and the fade-out
 * is never played. So keep the chain running for HOLD more seconds after the sound ends, then let it go. */
#ifndef HOLD
#define HOLD 10
#endif
static void set_awake(struct filter *f, int on)
{
	/* PipeWire does not recalculate the graph when always-process changes, but does when the block limit changes.
	 * Both limits are no lower than the usual maximum (8192), so the block size is not affected. */
	struct spa_dict_item it[2] = {
		SPA_DICT_ITEM_INIT("node.always-process", on ? "true" : "false"),
		SPA_DICT_ITEM_INIT("node.max-latency", on ? "16384/48000" : "8192/48000"),
	};
	if (f->awake == on) return;
	__atomic_store_n(&f->awake, on, __ATOMIC_RELAXED);
	pw_stream_update_properties(f->cap, &SPA_DICT_INIT(it, 2));
	pw_stream_update_properties(f->play, &SPA_DICT_INIT(it, 2));
}
static void on_sound(void *data, uint64_t count)
{
	struct filter *f = data;
	int snd = __atomic_load_n(&f->sound, __ATOMIC_ACQUIRE);
	struct timespec t = { snd ? 0 : HOLD, 0 };
	pw_loop_update_timer(pw_main_loop_get_loop(loop), f->timer, &t, NULL, false);
	if (snd) set_awake(f, 1);
}
static void on_hold(void *data, uint64_t exp)
{
	struct filter *f = data;
	if (!__atomic_load_n(&f->sound, __ATOMIC_ACQUIRE)) set_awake(f, 0);
}

static int verbose;
/* Event log, if the DECLICK_LOG variable is set. At most one line per second. A volume step is business as usual
 * and does not cause a log line by itself. */
static void count(struct filter *f, uint32_t *what, uint32_t add)
{
	if (!add) return;
	__atomic_fetch_add(what, add, __ATOMIC_RELAXED);
	if (verbose && what != &f->nstep) pw_loop_signal_event(pw_main_loop_get_loop(loop), f->note);
}
static void on_note(void *data, uint64_t cnt)
{
	struct filter *f = data;
	struct timespec t = { 1, 0 };
	if (f->waiting) return;
	f->waiting = 1;
	pw_loop_update_timer(pw_main_loop_get_loop(loop), f->nwait, &t, NULL, false);
}
static void on_note_write(void *data, uint64_t exp)
{
	struct filter *f = data;
	uint32_t *src[5] = { &f->nlost, &f->nend, &f->nsplice, &f->nstall, &f->nstep }, d[5];
	int i;
	f->waiting = 0;
	for (i = 0; i < 5; i++) {
		uint32_t v = __atomic_load_n(src[i], __ATOMIC_RELAXED);
		d[i] = v - f->seen[i];
		f->seen[i] = v;
	}
	fprintf(stderr, "pw-declick: %s, block %u: lost blocks %u, breaks without silence %u, splices %u, stalls %u, volume steps %u"
		" (total %u/%u/%u/%u/%u)\n", f->node, __atomic_load_n(&f->size, __ATOMIC_RELAXED),
		d[0], d[1], d[2], d[3], d[4], f->seen[0], f->seen[1], f->seen[2], f->seen[3], f->seen[4]);
}

static void process(struct filter *f)
{
	struct pw_buffer *in = NULL, *out, *t;
	const float *src[CH] = { NULL };
	uint32_t n = 0, c;
	struct timespec ts;
	int64_t now;
	float *dst[CH];
	int nch = 0;

	while ((t = pw_stream_dequeue_buffer(f->cap))) {        /* take the most recent one */
		if (in) pw_stream_queue_buffer(f->cap, in);
		in = t;
	}
	if (!(out = pw_stream_dequeue_buffer(f->play))) goto done;
	if (in && in->buffer->n_datas >= CH) {
		n = UINT32_MAX;
		for (c = 0; c < CH; c++) {
			struct spa_data *d = &in->buffer->datas[c];
			uint32_t off = SPA_MIN(d->chunk->offset, d->maxsize);
			uint32_t size = SPA_MIN(d->chunk->size, d->maxsize - off);
			if (!d->data) size = 0;
			else src[c] = SPA_PTROFF(d->data, off, const float);
			n = SPA_MIN(n, size / (uint32_t)sizeof(float));
		}
	}
	if (n == 0) {
		n = out->requested ? (uint32_t)SPA_MIN(out->requested, (uint64_t)8192) : 1024;
		for (c = 0; c < CH; c++) src[c] = NULL;
	}
	for (c = 0; c < out->buffer->n_datas; c++)
		n = SPA_MIN(n, out->buffer->datas[c].maxsize / (uint32_t)sizeof(float));
	n = SPA_MIN(n, (uint32_t)MAXN);
	/* The graph may have stopped in the middle of a sound. The old state has nothing to do with the new sound. */
	clock_gettime(CLOCK_BOOTTIME, &ts);
	now = SPA_TIMESPEC_TO_NSEC(&ts);
	__atomic_store_n(&f->size, n, __ATOMIC_RELAXED);
	uint32_t driver = __atomic_load_n(&f->driver, __ATOMIC_RELAXED), wired = __atomic_load_n(&f->wired, __ATOMIC_RELAXED);
	uint32_t sink = __atomic_load_n(&f->sink, __ATOMIC_RELAXED);
	if (now - f->last > STALL) {
		count(f, &f->nstall, !f->ch[0].silent || !f->ch[1].silent);
		for (c = 0; c < CH; c++) chan_reset(&f->ch[c]);
		f->plc = 0;
		f->base = wired;
		f->late = f->hold && !f->last ? FIRST * n : 0;
	}
	f->last = now;
	/* After 10 s of silence EasyEffects disconnects its effects. When sound is back, it first runs on the clock of its own
	 * input. 0.1 s later it connects the effects again, the last one first: the clock of the device takes over, and
	 * when the input itself is linked, 10-90 ms later, sound gets through. Nobody has heard anything until then: start over,
	 * otherwise the fade-in is spent in vain and the sound comes in at full level in the middle of a wave. */
	int over = f->hold && driver != f->led && f->led == sink;
	if (!f->late && f->led != sink) f->base = wired;    /* links made while the effects are connected: meters and the like */
	if (over) f->late = LONG;
	if (f->late && driver != sink && wired != f->base) {
		over = 1;
		f->base = wired;
		f->late = SPA_MAX(JOIN, (int)n);
	}
	if (over) {
		for (c = 0; c < CH; c++) chan_reset(&f->ch[c]);
		f->plc = 0;
	}
	f->led = driver;
	int lost = f->plc;
	if (n > 0) {
		if (src[0] && src[1]) { if (f->plc) { count(f, &f->nlost, 1); resume(f, src, n); } }
		else if (!f->plc && (!f->ch[0].silent || !f->ch[1].silent)) conceal(f, src, n);
		else { count(f, &f->nend, f->plc); f->plc = 0; }        /* second loss in a row: run_all plays the fade-out, the old sound is no longer needed */
	}
	for (c = 0; c < CH; c++) f->ch[c].wait = f->late;
	f->late = SPA_MAX(f->late - (int)n, 0);
	if (lost || f->plc) for (c = 0; c < CH; c++) f->ch[c].rlen = 0;     /* there was a loss: the history is broken */
	else if (n && src[0] && src[1]) {
		int r = check_step(f->ch, src, CH, n);
		count(f, r == 2 ? &f->nsplice : &f->nstep, r != 0);
	}
	for (c = 0; c < out->buffer->n_datas; c++) {
		struct spa_data *d = &out->buffer->datas[c];
		if (d->data) {
			if (c < CH) dst[nch++] = d->data;
			else memset(d->data, 0, n * sizeof(float));
		}
		d->chunk->offset = 0;
		d->chunk->stride = sizeof(float);
		d->chunk->size = n * sizeof(float);
	}
	if (nch == CH) run_all(f->ch, src, dst, CH, n);
	else for (c = 0; c < (uint32_t)nch; c++) memset(dst[c], 0, n * sizeof(float));
	pw_stream_queue_buffer(f->play, out);
	int snd = !f->ch[0].silent || !f->ch[1].silent;
	if (snd != f->sound) {
		__atomic_store_n(&f->sound, snd, __ATOMIC_RELEASE);
		pw_loop_signal_event(pw_main_loop_get_loop(loop), f->ev);
	}
done:
	if (in) pw_stream_queue_buffer(f->cap, in);
}

static void on_play_process(void *data)
{
	struct filter *f = data;
	__atomic_store_n(&f->busy, ++f->calls << 1 | 1, __ATOMIC_RELAXED);     /* never 0 */
	process(f);
	__atomic_store_n(&f->busy, 0, __ATOMIC_RELAXED);
}

static void on_cap_process(void *data)
{
	struct filter *f = data;
	struct pw_buffer *b;
	if (pw_stream_trigger_process(f->play) < 0)
		while ((b = pw_stream_dequeue_buffer(f->cap)))
			pw_stream_queue_buffer(f->cap, b);
}

static int failed;
static struct spa_source *repair;
static void on_state(void *data, enum pw_stream_state old, enum pw_stream_state st, const char *err)
{
	struct filter *f = data;
	if (f->closing) return;
	if (st == PW_STREAM_STATE_ERROR) {      /* a stream must not be destroyed from its own callback */
		fprintf(stderr, "pw-declick: error in the filter for %s: %s\n", f->node, err ? err : "unknown");
		f->broken = 1;
		pw_loop_signal_event(pw_main_loop_get_loop(loop), repair);
	} else if (st == PW_STREAM_STATE_UNCONNECTED && old != st) {
		fprintf(stderr, "pw-declick: connection lost\n");
		failed = 1;
		pw_main_loop_quit(loop);
	}
}
static void on_io(void *data, uint32_t id, void *area, uint32_t size)
{
	struct filter *f = data;
	if (id == SPA_IO_Position && area && size >= sizeof(struct spa_io_position))
		__atomic_store_n(&f->driver, ((struct spa_io_position *)area)->clock.id, __ATOMIC_RELAXED);
}
static const struct pw_stream_events cap_ev = { PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .process = on_cap_process };
static const struct pw_stream_events play_ev = { PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .io_changed = on_io, .process = on_play_process };

static int start(struct filter *f, struct pw_core *core, const char *name, const char *target)
{
	uint8_t buf[1024];
	struct spa_pod_builder b;
	const struct spa_pod *p[1];
	struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32P,
		.rate = rate, .channels = CH, .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR });
	struct pw_properties *pr;

	for (int c = 0; c < CH; c++) chan_reset(&f->ch[c]);
	f->hold = strcmp(target, EE_SINK) == 0;
	f->ev = pw_loop_add_event(pw_main_loop_get_loop(loop), on_sound, f);
	f->timer = pw_loop_add_timer(pw_main_loop_get_loop(loop), on_hold, f);
	f->note = pw_loop_add_event(pw_main_loop_get_loop(loop), on_note, f);
	f->nwait = pw_loop_add_timer(pw_main_loop_get_loop(loop), on_note_write, f);
	snprintf(f->target, sizeof(f->target), "{ \"node.name\": \"%s\" }", target);

	pr = pw_properties_new("media.type", "Audio", "media.class", "Audio/Sink",
		"node.virtual", "true", "node.pause-on-idle", "false", "filter.smart", "true",
		"state.restore-props", "false",         /* a remembered volume would be applied on top of that of the program */
		"filter.smart.target", f->target, NULL);
	pw_properties_setf(pr, "node.name", "declick_%s", name);
	pw_properties_setf(pr, "node.description", "Declick (%s)", name);
	pw_properties_setf(pr, "media.name", "Declick (%s)", name);
	pw_properties_setf(pr, "filter.smart.name", "declick-%s", name);
	pw_properties_setf(pr, "node.link-group", "declick-%s", name);
	if (!(f->cap = pw_stream_new(core, "declick capture", pr))) return -1;

	pr = pw_properties_new("media.type", "Audio", "media.class", "Stream/Output/Audio/Internal",
		"node.virtual", "true", "node.passive", "true",
		/* It must fall asleep when idle, no "node.pause-on-idle" here. WirePlumber suspends an idle input after 5 s; an output
		 * left awake then waits for it in every cycle, and whatever plays past this filter (EasyEffects) is one block late. */
		"stream.dont-remix", "true", "state.restore-props", "false", NULL);
	pw_properties_setf(pr, "node.name", "declick_%s_out", name);
	pw_properties_setf(pr, "node.description", "Declick (%s)", name);
	pw_properties_setf(pr, "media.name", "Declick (%s)", name);
	pw_properties_setf(pr, "node.link-group", "declick-%s", name);
	if (!(f->play = pw_stream_new(core, "declick playback", pr))) return -1;

	pw_stream_add_listener(f->cap, &f->lcap, &cap_ev, f);
	pw_stream_add_listener(f->play, &f->lplay, &play_ev, f);

	/* The input first: it starts the output in the same cycle, hence the ASYNC flag, as in module-filter-chain. */
	spa_pod_builder_init(&b, buf, sizeof(buf));
	p[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
	if (pw_stream_connect(f->cap, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_ASYNC, p, 1) < 0) return -1;
	spa_pod_builder_init(&b, buf, sizeof(buf));
	p[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
	return pw_stream_connect(f->play, PW_DIRECTION_OUTPUT, PW_ID_ANY, PW_STREAM_FLAG_AUTOCONNECT |
			PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_TRIGGER, p, 1);
}

static struct filter flt[MAXF];
static struct pw_core *the_core;
/* Run at the graph rate: resampling smears a break and it can no longer be recognised. */
static void on_core_info(void *data, const struct pw_core_info *info)
{
	const char *s = info->props ? spa_dict_lookup(info->props, "default.clock.rate") : NULL;
	int r = s ? atoi(s) : 0;
	if (r >= 8000) rate = r;
}
/* The connection is gone. Usually the filters notice it themselves, but there may be none. */
static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	if (id != PW_ID_CORE || res != -EPIPE) return;
	fprintf(stderr, "pw-declick: lost connection to PipeWire: %s\n", message);
	failed = 1;
	pw_main_loop_quit(loop);
}
static struct pw_registry *reg;
static void add_filter(const char *name, const char *target, uint32_t id)
{
	struct filter *f = NULL;
	int i;
	for (i = MAXF - 1; i >= 0; i--) {
		if (!flt[i].node[0]) f = &flt[i];
		else if (!strcmp(flt[i].node, target)) {                /* already there */
			__atomic_store_n(&flt[i].sink, id, __ATOMIC_RELAXED);
			return;
		}
	}
	if (!f) { fprintf(stderr, "pw-declick: too many outputs, no filter for %s\n", target); return; }
	snprintf(f->node, sizeof(f->node), "%s", target);
	f->sink = id;
	if (start(f, the_core, name, target) < 0) {
		fprintf(stderr, "pw-declick: failed to create a filter for %s\n", target);
		failed = 1;
		pw_main_loop_quit(loop);
		return;
	}
	fprintf(stderr, "pw-declick: filter for %s\n", target);
}
/* Without its device a filter is useless: it would remain as an output that leads nowhere. */
static void remove_filter(const char *target)
{
	struct pw_loop *l = pw_main_loop_get_loop(loop);
	int i;
	for (i = 0; i < MAXF; i++) {
		struct filter *f = &flt[i];
		if (!f->node[0] || strcmp(f->node, target)) continue;
		f->closing = 1;
		/* the input first: it starts the output. Destroy them only once the audio thread no longer touches either. */
		pw_stream_disconnect(f->cap);
		pw_stream_disconnect(f->play);
		pw_stream_destroy(f->cap);
		pw_stream_destroy(f->play);
		pw_loop_destroy_source(l, f->ev);
		pw_loop_destroy_source(l, f->timer);
		pw_loop_destroy_source(l, f->note);
		pw_loop_destroy_source(l, f->nwait);
		memset(f, 0, sizeof(*f));
		fprintf(stderr, "pw-declick: removed filter for %s\n", target);
		return;
	}
}

/* An output we watch. The filter is stereo: 5.1 would lose centre and rear, mono would lose the right channel,
 * so such outputs get no filter and the audio goes straight to them. */
struct device {
	struct spa_list link;
	struct pw_proxy *proxy;
	struct spa_hook hook;
	uint32_t id;
	int stereo, by_format;          /* according to the properties and to the format: 1, 0, or -1 if they do not say */
	int coded;                      /* accepts AC3 and the like: such sound needs the output for itself */
	int asked, seq;                 /* the formats were requested; until the answer to seq they are not complete */
	uint32_t last;                  /* number of the last format received, UINT32_MAX when a new list is to come */
	int fails, resting;             /* errors in a row; no filter for a while after an error */
	int64_t due;                    /* until when, ns */
	char target[512];
};
static struct spa_list devices;
/* 1: stereo, 0: not, -1: the properties do not say */
static int is_stereo(const struct spa_dict *p)
{
	const char *pos = spa_dict_lookup(p, "audio.position"), *n = spa_dict_lookup(p, "audio.channels");
	char s[256], *save, *w;
	int k = 0, ok = 1;
	if (n && atoi(n) != CH) return 0;
	if (!pos) return n ? 1 : -1;
	snprintf(s, sizeof(s), "%s", pos);
	for (w = strtok_r(s, "[], \"\t", &save); w; w = strtok_r(NULL, "[], \"\t", &save), k++)
		ok &= k < CH && !strcmp(w, k ? "FR" : "FL");
	return ok && k == CH;
}
static void decide(struct device *d)
{
	int stereo = d->stereo >= 0 ? d->stereo : d->by_format;
	if (d->seq || d->resting || stereo < 0) return;
	if (stereo && !d->coded) add_filter(!strcmp(d->target, EE_SINK) ? "easyeffects" : d->target, d->target, d->id);
	else remove_filter(d->target);
}
static void on_device_info(void *data, const struct pw_node_info *info)
{
	struct device *d = data;
	uint32_t want[] = { SPA_PARAM_EnumFormat, SPA_PARAM_EnumPortConfig };
	if (!(info->change_mask & PW_NODE_CHANGE_MASK_PROPS) || !info->props) return;
	d->stereo = is_stereo(info->props);
	if (!d->asked && (d->stereo < 0 || strstr(d->target, "hdmi") || strstr(d->target, "iec958"))) {
		d->asked = 1;
		pw_node_subscribe_params((struct pw_node *)d->proxy, want, 2);
		d->seq = pw_core_sync(the_core, PW_ID_CORE, 0);
	}
	decide(d);
}
/* The formats of an output, one call for each. They tell two things the properties may not: the number of channels
 * (a Bluetooth headset) and whether encoded sound was enabled for this output (HDMI, S/PDIF).
 * PipeWire 1.7 gives them inside EnumPortConfig, older versions as EnumFormat. */
#define INTERNAL_FORMAT 7       /* SPA_PARAM_PORT_CONFIG_internalFormat, by number: the headers of 1.6 do not have it */
static void on_device_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
	struct device *d = data;
	struct spa_audio_info_raw a = { 0 };
	const struct spa_pod_prop *p;
	uint32_t type, sub, i, n, how, *v;
	int first;
	if (!param || (id != SPA_PARAM_EnumFormat && id != SPA_PARAM_EnumPortConfig)) return;
	if (id == SPA_PARAM_EnumPortConfig) {
		if (!(p = spa_pod_find_prop(param, NULL, INTERNAL_FORMAT))) return;     /* 1.6: no format in it */
		param = &p->value;
	}
	if (spa_format_parse(param, &type, &sub) < 0 || type != SPA_MEDIA_TYPE_audio) return;
	/* a new list; 1.7 does not always count from 0 */
	first = index <= d->last;
	d->last = index;
	if (first) d->coded = 0;
	if (sub == SPA_MEDIA_SUBTYPE_iec958 && (p = spa_pod_find_prop(param, NULL, SPA_FORMAT_AUDIO_iec958Codec))) {
		struct spa_pod *val = spa_pod_get_values(&p->value, &n, &how);
		v = SPA_POD_BODY(val);
		if (val->type == SPA_TYPE_Id) for (i = 0; i < n; i++) d->coded |= v[i] != SPA_AUDIO_IEC958_CODEC_PCM;
	}
	if (sub == SPA_MEDIA_SUBTYPE_raw && first && spa_format_audio_raw_parse(param, &a) >= 0)
		/* no channels listed: the output accepts any, give it stereo */
		d->by_format = a.channels == 0 || (a.channels == CH && (SPA_FLAG_IS_SET(a.flags, SPA_AUDIO_FLAG_UNPOSITIONED) ||
			(a.position[0] == SPA_AUDIO_CHANNEL_FL && a.position[1] == SPA_AUDIO_CHANNEL_FR)));
	d->seq = pw_core_sync(the_core, PW_ID_CORE, 0);         /* decide when the last one has arrived */
}
static void on_core_done(void *data, uint32_t id, int seq)
{
	struct device *d;
	if (id == PW_ID_CORE) spa_list_for_each(d, &devices, link) if (d->seq && d->seq == seq) { d->seq = 0; d->last = UINT32_MAX; decide(d); }
}
/* A stream error concerns one output: usually another program holds it for itself. Its sound goes past the filter then.
 * Try again later, less and less often. */
static struct spa_source *rest;
static int64_t clock_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return SPA_TIMESPEC_TO_NSEC(&t);
}
static void on_rest(void *data, uint64_t exp)
{
	struct device *d;
	int64_t now = clock_ns(), next = 0;
	struct timespec t;
	spa_list_for_each(d, &devices, link) {
		if (d->resting && d->due <= now) { d->resting = 0; decide(d); }
		if (d->resting && (!next || d->due < next)) next = d->due;
	}
	if (!next) return;
	t.tv_sec = next / SPA_NSEC_PER_SEC;
	t.tv_nsec = next % SPA_NSEC_PER_SEC;
	pw_loop_update_timer(pw_main_loop_get_loop(loop), rest, &t, NULL, true);
}
static void on_repair(void *data, uint64_t count)
{
	static const int pause[] = { 5, 30, 120, 600 };
	struct device *d;
	int64_t now = clock_ns();
	int i;
	for (i = 0; i < MAXF; i++) {
		if (!flt[i].node[0] || !flt[i].broken) continue;
		spa_list_for_each(d, &devices, link) {
			if (strcmp(d->target, flt[i].node)) continue;
			d->resting = 1;
			if (now > d->due + 600 * SPA_NSEC_PER_SEC) d->fails = 0;        /* it has worked for 10 minutes */
			d->due = now + pause[d->fails] * SPA_NSEC_PER_SEC;
			if (d->fails + 1 < (int)SPA_N_ELEMENTS(pause)) d->fails++;
		}
		char target[sizeof(flt[i].node)];
		memcpy(target, flt[i].node, sizeof(target));
		remove_filter(target);
	}
	on_rest(NULL, 0);
}
static const struct pw_node_events dev_ev = { PW_VERSION_NODE_EVENTS, .info = on_device_info, .param = on_device_param };

static void on_global(void *data, uint32_t id, uint32_t perm, const char *type, uint32_t ver, const struct spa_dict *p)
{
	const char *n, *mc;
	struct pw_proxy *proxy;
	struct device *d;
	if (p && !strcmp(type, PW_TYPE_INTERFACE_Link) && (n = spa_dict_lookup(p, PW_KEY_LINK_OUTPUT_NODE)))
		for (int i = 0; i < MAXF; i++)
			if (flt[i].node[0] && flt[i].sink == (uint32_t)atoi(n)) __atomic_fetch_add(&flt[i].wired, 1, __ATOMIC_RELAXED);
	if (!p || strcmp(type, PW_TYPE_INTERFACE_Node)) return;
	n = spa_dict_lookup(p, "node.name");
	mc = spa_dict_lookup(p, "media.class");
	if (!n || !mc || strcmp(mc, "Audio/Sink") || (strncmp(n, "alsa_output.", 12) && strncmp(n, "bluez_output.", 13) && strcmp(n, EE_SINK))) return;
	if (!(proxy = pw_registry_bind(reg, id, type, PW_VERSION_NODE, sizeof(struct device)))) return;
	d = pw_proxy_get_user_data(proxy);
	d->proxy = proxy;
	d->stereo = d->by_format = -1;
	d->last = UINT32_MAX;
	d->id = id;
	snprintf(d->target, sizeof(d->target), "%s", n);
	spa_list_append(&devices, &d->link);
	pw_node_add_listener((struct pw_node *)proxy, &d->hook, &dev_ev, d);
}
static void on_global_remove(void *data, uint32_t id)
{
	struct device *d, *o;
	int again = 0;
	spa_list_for_each(d, &devices, link) {
		if (d->id != id) continue;
		spa_list_for_each(o, &devices, link) again |= o != d && !strcmp(o->target, d->target);
		if (!again) remove_filter(d->target);   /* otherwise the device is already back under the same name */
		spa_list_remove(&d->link);
		spa_hook_remove(&d->hook);
		pw_proxy_destroy(d->proxy);
		return;
	}
}
static const struct pw_core_events core_ev = { PW_VERSION_CORE_EVENTS, .info = on_core_info, .done = on_core_done, .error = on_core_error };
static const struct pw_registry_events reg_ev = { PW_VERSION_REGISTRY_EVENTS, .global = on_global, .global_remove = on_global_remove };

/* Tells systemd that we are alive (WatchdogSec in the unit). Silent if the audio thread is stuck in one call: a filter that
 * does not answer leaves the output without sound, systemd restarts it then. */
static void on_beat(void *data, uint64_t exp)
{
	static const char msg[] = "WATCHDOG=1";
	const char *path = getenv("NOTIFY_SOCKET");
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int i, fd, stuck = 0;
	for (i = 0; i < MAXF; i++) {
		uint32_t busy = __atomic_load_n(&flt[i].busy, __ATOMIC_RELAXED);
		stuck |= busy && busy == flt[i].stuck;
		flt[i].stuck = busy;
	}
	if (stuck || !path || strlen(path) >= sizeof(a.sun_path)) return;
	if ((fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0) return;
	memcpy(a.sun_path, path, strlen(path));
	if (a.sun_path[0] == '@') a.sun_path[0] = 0;
	sendto(fd, msg, sizeof(msg) - 1, MSG_NOSIGNAL, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + strlen(path));
	close(fd);
}

static void on_signal(void *data, int sig) { pw_main_loop_quit(loop); }

#ifndef DECLICK_NO_MAIN
int main(int argc, char **argv)
{
	struct pw_context *ctx;
	struct pw_core *core;
	int i;

	for (i = 0; i <= FADE; i++) curve[i] = 0.5f + 0.5f * cosf((float)M_PI * i / FADE);
	pw_init(&argc, &argv);
	loop = pw_main_loop_new(NULL);
	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGINT, on_signal, NULL);
	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGTERM, on_signal, NULL);
	ctx = pw_context_new(pw_main_loop_get_loop(loop), NULL, 0);
	if (!ctx || !(core = pw_context_connect(ctx, NULL, 0))) { fprintf(stderr, "pw-declick: cannot connect to PipeWire\n"); return 1; }
	static struct spa_hook lreg, lcore;
	the_core = core;
	pw_core_add_listener(core, &lcore, &core_ev, NULL);     /* the rate arrives before the list of devices */
	verbose = getenv("DECLICK_LOG") != NULL;
	spa_list_init(&devices);
	repair = pw_loop_add_event(pw_main_loop_get_loop(loop), on_repair, NULL);
	rest = pw_loop_add_timer(pw_main_loop_get_loop(loop), on_rest, NULL);
	struct timespec every = { 3, 0 };
	pw_loop_update_timer(pw_main_loop_get_loop(loop), pw_loop_add_timer(pw_main_loop_get_loop(loop), on_beat, NULL), &every, &every, false);
	reg = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(reg, &lreg, &reg_ev, NULL);
	pw_main_loop_run(loop);
	return failed;
}
#endif
