/* Checks the whole on_play_process path without PipeWire: lost blocks, a stopped graph, a silent channel, balance.
 * Built and run by tests/offline.py. The buffer queue and the clock are fake, the processing is real.
 * Without arguments: the checks. With a number: a random run (for -fsanitize=address,undefined). */
#include <stdlib.h>
#include <time.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

static struct pw_buffer *fake_dequeue(struct pw_stream *s);
static int fake_queue(struct pw_stream *s, struct pw_buffer *b) { return 0; }
static int fake_signal(struct pw_loop *l, struct spa_source *s) { return 0; }
static long long now_ns = 1000000000LL;
static int fake_clock(clockid_t id, struct timespec *t) { t->tv_sec = now_ns / 1000000000; t->tv_nsec = now_ns % 1000000000; return 0; }
static double timer;     /* what a timer was last set to, s */
#undef pw_loop_update_timer
#undef pw_loop_destroy_source
#define pw_loop_update_timer(l, s, t, every, absolute) (timer = (t)->tv_sec + (t)->tv_nsec * 1e-9)
#define pw_loop_destroy_source(l, s) (void)(l)
#define pw_stream_disconnect(s) (void)(s)
#define pw_stream_destroy(s) (void)(s)
#define pw_stream_dequeue_buffer fake_dequeue
#define pw_stream_queue_buffer fake_queue
#define pw_loop_signal_event fake_signal
#define pw_main_loop_get_loop(l) NULL
#define clock_gettime fake_clock
#define DECLICK_NO_MAIN
#ifndef SRC
#define SRC "../pw-declick.c"
#endif
#include SRC

#define B 1024
#define CAP ((struct pw_stream *)1)
#define PLAY ((struct pw_stream *)2)
static struct filter F;
static float ib[2][MAXN], ob[2][MAXN];
static struct spa_chunk ic[2], oc[2];
static struct spa_data id[2], od[2];
static struct spa_buffer ibuf = { .n_datas = 2, .datas = id }, obuf = { .n_datas = 2, .datas = od };
static struct pw_buffer IB = { .buffer = &ibuf }, OB = { .buffer = &obuf };
static int have_in, have_out, bad;

static struct pw_buffer *fake_dequeue(struct pw_stream *s)
{
	int *have = s == CAP ? &have_in : &have_out;
	if (!*have) return NULL;
	*have = 0;
	return s == CAP ? &IB : &OB;
}
static void reset(void)
{
	int i, c;
	memset(&F, 0, sizeof(F));
	F.cap = CAP; F.play = PLAY;
	for (i = 0; i <= FADE; i++) curve[i] = 0.5f + 0.5f * cosf((float)M_PI * i / FADE);
	for (c = 0; c < 2; c++) {
		chan_reset(&F.ch[c]);
		id[c] = (struct spa_data){ .data = ib[c], .maxsize = sizeof(ib[c]), .chunk = &ic[c] };
		od[c] = (struct spa_data){ .data = ob[c], .maxsize = sizeof(ob[c]), .chunk = &oc[c] };
	}
}
/* l == NULL: the block did not arrive */
static void block(const float *l, const float *r, int n)
{
	have_in = l != NULL; have_out = 1;
	if (l) {
		memcpy(ib[0], l, n * sizeof(float)); memcpy(ib[1], r, n * sizeof(float));
		ic[0].size = ic[1].size = n * sizeof(float);
	}
	OB.requested = n;
	on_play_process(&F);
	now_ns += n * 1000000000LL / RATE;
}
static float peak(const float *x, int n) { float m = 0; for (int i = 0; i < n; i++) m = fmaxf(m, fabsf(x[i])); return m; }
static void check(const char *name, double value, double limit)
{
	int ok = value <= limit;
	bad += !ok;
	printf("%s %s: %.4f (limit %.4f)\n", ok ? "OK  " : "FAIL", name, value, limit);
}
static void sine(float *x, int n, float a, float w, float ph) { for (int i = 0; i < n; i++) x[i] = a * sinf(i * w + ph); }

static float L[64 * B], R[64 * B], Z[B];
static void play20(void) { sine(L, 20 * B, .5f, .05f, .7f); for (int b = 0; b < 20; b++) block(L + b * B, L + b * B, B); }

/* The volume changed while the right channel was silent. Then sound starts on the right: it must not be amplified. */
static void silent_channel(void)
{
	float worst = 0;
	for (float u = .1f; u < .95f; u += .1f) {
		reset();
		for (int i = 0; i < 60 * B; i++) {
			L[i] = .5f * sinf(i * .05f) * (i >= 20 * B ? u : 1);
			R[i] = i >= 40 * B ? .3f * sinf((i - 40 * B) * .04f) : 0;
		}
		for (int b = 0; b < 60; b++) { block(L + b * B, R + b * B, B); worst = fmaxf(worst, peak(ob[1], B)); }
	}
	check("channel silent during a volume step, peak (input 0.3)", worst, .301);
}
/* Two or more blocks were lost, then a pause. The new sound must not contain the old one. */
static void lost_blocks(void)
{
	float q[B], ref[B], d = 0;
	int b;
	sine(q, B, .001f, .1f, 0);
	reset(); block(Z, Z, B); block(q, q, B); memcpy(ref, ob[0], sizeof(ref));
	for (int gap = 6; gap < 30; gap += 5) {
		reset(); play20();
		for (b = 0; b < gap; b++) block(NULL, NULL, B);
		block(q, q, B);
		for (int i = 0; i < B; i++) d = fmaxf(d, fabsf(ob[0][i] - ref[i]));
	}
	check("lost blocks: old sound left in the new one", d, 1e-6);
}
/* A single lost block is still filled without jumps */
static void one_lost_block(void)
{
	float prev = 0, j = 0, quiet = 1;
	reset(); play20(); prev = ob[0][B - 1];
	sine(L, 30 * B, .5f, .05f, .7f);
	for (int b = 20; b < 26; b++) {
		if (b == 21) block(NULL, NULL, B); else block(L + b * B, L + b * B, B);
		for (int i = 0; i < B; i++) { j = fmaxf(j, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		quiet = fminf(quiet, peak(ob[0], B));
	}
	check("one lost block: largest jump (the wave itself 0.025)", j, .05);
	check("one lost block: volume dip", .5 - quiet, .1);
}
/* After a filled block the music goes on as it was: what played before the loss must not be compared with what comes after */
static void after_a_loss(void)
{
	float d = 0;
	for (int k = 0; k < 20; k++) {
		reset(); srand(k);
		for (int i = 0; i < 30 * B; i++) L[i] = .3f * sinf(i * .05f) * expf(-(i % 9000) / 3000.f) + .1f * sinf(i * .31f + k) + .02f * (rand() / (float)RAND_MAX - .5f);
		for (int b = 0; b < 30; b++) {
			if (b == 20) block(NULL, NULL, B); else block(L + b * B, L + b * B, B);
			if (b > 20) for (int i = b == 21 ? XF : 0; i < B; i++) d = fmaxf(d, fabsf(ob[0][i] - L[b * B + i]));
		}
	}
	check("one lost block: change of the music after it", d, 1e-6);
}
/* The sound swells at the moment of the pause. Continued as it is, it would become louder than the music ever was. */
static void swelling(void)
{
	float worst = 0;
	for (int k = 0; k < 160; k++) {
		reset();
		for (int i = 0; i < 20 * B; i++) L[i] = .5f * sinf((i - 20 * B) * (.004f + .003f * (k % 20)) + k) * expf((i - 20 * B) / (300.f + 200 * (k / 20)));
		for (int b = 0; b < 20; b++) block(L + b * B, L + b * B, B);
		float around = peak(L + 20 * B - BN, BN), tail = 0;
		for (int b = 0; b < 3; b++) { block(Z, Z, B); tail = fmaxf(tail, peak(ob[0], B)); }
		worst = fmaxf(worst, tail / around);
	}
	check("pause while the sound swells: tail to the sound before it", worst, 1.27);
}
/* The graph stopped in the middle of a sound and came back after 5 s */
static void graph_stopped(void)
{
	float q[B], ref[B], d = 0;
	sine(q, B, .001f, .1f, 0);
	reset(); block(Z, Z, B); block(q, q, B); memcpy(ref, ob[0], sizeof(ref));
	reset(); play20(); now_ns += 5000000000LL; block(q, q, B);
	for (int i = 0; i < B; i++) d = fmaxf(d, fabsf(ob[0][i] - ref[i]));
	check("graph stopped for 5 s: old sound left in the new one", d, 1e-6);
	/* a call that is 60 ms late (overload) does not count as a stop */
	reset(); play20(); now_ns += 60000000LL;
	sine(L, 21 * B, .5f, .05f, .7f); block(L + 20 * B, L + 20 * B, B);
	d = 0;
	for (int i = 0; i < B; i++) d = fmaxf(d, fabsf(ob[0][i] - L[20 * B + i]));
	check("60 ms delay: change of continuous sound", d, 1e-6);
}
/* A cut-off with a few zeros already at the end of the block */
static void cut_before_block_end(void)
{
	float worst = 0;
	for (int z = 0; z < 12; z++) {
		float prev = 0;
		reset();
		for (int i = 0; i < 22 * B; i++) L[i] = i < 20 * B - z ? .5f * cosf((i - (20 * B - z)) * .02f) : 0;
		for (int b = 0; b < 22; b++) {
			block(L + b * B, L + b * B, B);
			for (int i = 0; i < B; i++) { if (b >= 18) worst = fmaxf(worst, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("cut-off 0-11 samples before the block end: jump (the wave itself 0.01)", worst, .02);
}
/* The volume was cut to a fifth and a drum hit came 5 ms later. The correction must run faster, not be dropped. */
static void beat_after_step(void)
{
	float out;
	reset(); trig = splices = 0;
	for (int i = 0; i < 22 * B; i++)
		L[i] = sinf(i * .05f) * (i < 20 * B ? .3f : i < 20 * B + 240 ? .06f : .18f);
	for (int b = 0; b < 21; b++) block(L + b * B, L + b * B, B);
	out = peak(ob[0], B);
	check("hit right after lowering the volume: correction dropped", trig != 1 || splices, 0);
	check("hit right after lowering the volume: peak (music before 0.3)", out, .3 * 1.26);
}
/* Losses next to other breaks. One character per block: '.' sound, 'x' lost block, '0' pause,
 * 's' seek (new phase of the wave), 'v' half the volume. Returns the largest jump in the output. */
static float loss_jump(const char *plan, int n, int hold)
{
	static float a[MAXN];
	float prev = 0, j = 0, vol = .5f, ph = .7f;
	reset(); F.hold = hold; F.awake = 1;
	for (int k = -16 * B / n; k < 0 || plan[k]; k++) {
		char e = k < 0 ? '.' : plan[k];
		if (e == 's') ph += 2.f;
		if (e == 'v') vol *= .5f;
		for (int i = 0; i < n; i++, ph += .05f) a[i] = e == '0' ? 0 : vol * sinf(ph);
		ph = fmodf(ph, 2 * (float)M_PI);
		block(e == 'x' ? NULL : a, a, n);
		for (int i = 0; i < n; i++) { j = fmaxf(j, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
	}
	return j;
}
static void losses(void)
{
	static const struct { const char *name, *plan; } t[] = {
		{ "every other block", "x.x.x.x..." }, { "two in a row and one more", "xx.x.xx.x..." }, { "right after a pause", "00.x...00.x.x..." },
		{ "right after a seek with a pause", "0s.x..0sx..0s..x..." }, { "after a volume step", "vx.x.x....x..." },
	};
	static const int size[] = { 128, 256, 480, 1024, 2048, 8192 };
	char name[200], plan[401];
	float w = 0;
	for (int k = 0; k < 5; k++) {
		w = 0;
		for (int s = 0; s < 6; s++) w = fmaxf(w, loss_jump(t[k].plan, size[s], 0));
		snprintf(name, sizeof(name), "losses, %s: jump (the wave itself 0.025)", t[k].name);
		check(name, w, .06);
	}
	srand(11); w = 0;
	for (int k = 0; k < 60; k++) {
		for (int i = 0; i < 400; i++) { int q = rand() % 20; plan[i] = q < 5 ? 'x' : q == 5 ? '0' : '.'; }
		plan[400] = 0;
		w = fmaxf(w, loss_jump(plan, size[k % 5], k & 1));
	}
	check("losses and pauses mixed: jump (the wave itself 0.025)", w, .06);
}
/* Left and right play different things. Each ear has to hear its own wave going on after a pause, not a mixture. */
static void unrelated_channels(void)
{
	float worst = 0;
	for (int k = 0; k < 24; k++) {
		reset(); srand(k);
		for (int i = 0; i < 21 * B; i++) {
			L[i] = .4f * sinf(i * (.01f + .002f * k) + k) + .2f * sinf(i * .023f + 2 * k);
			R[i] = .5f * (rand() / (float)RAND_MAX - .5f) + .3f * sinf(i * .9f + k) * (i % 5000 < 900);
		}
		for (int b = 0; b < 21; b++) block(b < 20 ? L + b * B : Z, b < 20 ? R + b * B : Z, B);
		for (int i = 0; i < 8; i++) worst = fmaxf(worst, fabsf(ob[0][i] - L[20 * B + i]));
	}
	check("pause, left and right unrelated: the left wave goes on, error", worst, .002);
}
/* Balance: on pause and resume both channels must behave alike, otherwise the sound is heard from one side */
static void balance(void)
{
	float rise = 0, fall = 0, hole = 0;
	for (int k = 0; k < 16; k++) {          /* resume: the channels differ in phase, one may start at a zero of the wave */
		reset(); play20(); for (int b = 0; b < 4; b++) block(Z, Z, B);
		sine(L, 2 * B, .4f, .05f, k * .4f + .05f); sine(R, 2 * B, .4f, .05f, k * .4f + 1.6f);
		for (int b = 0; b < 2; b++) {
			block(L + b * B, R + b * B, B);
			for (int i = 0; i < B; i++) if (fabsf(L[b * B + i]) > .1f && fabsf(R[b * B + i]) > .1f)
				rise = fmaxf(rise, fabsf(ob[0][i] / L[b * B + i] - ob[1][i] / R[b * B + i]));
		}
	}
	srand(3);
	for (int k = 0; k < 16; k++) {          /* pause: a pure tone on the left, the same tone 12 dB lower with noise on the right */
		float e[2] = { 0 };
		reset();
		for (int i = 0; i < 20 * B; i++) { L[i] = .4f * sinf(i * .05f + k); R[i] = .1f * sinf(i * .05f + k + 1) + .6f * (rand() / (float)RAND_MAX - .5f); }
		for (int b = 0; b < 20; b++) block(L + b * B, R + b * B, B);
		block(Z, Z, B);
		for (int c = 0; c < 2; c++) for (int i = B / 2; i < B; i++) e[c] += ob[c][i] * ob[c][i];
		fall = fmaxf(fall, fabsf(10 * log10f((e[0] + 1e-12f) / (e[1] + 1e-12f)) - 12));
	}
	for (int z = 1; z < 8; z++) for (int k = 0; k < 16; k++) {      /* cut-off near the end of a block: one channel at a zero of the wave */
		float prev = 0;
		reset(); sine(L, 21 * B, .4f, .05f, k * .4f); sine(R, 21 * B, .4f, .05f, k * .4f + 1.6f);
		for (int i = 20 * B - z; i < 21 * B; i++) L[i] = R[i] = 0;
		for (int b = 0; b < 21; b++) {
			block(L + b * B, R + b * B, B);
			for (int i = 0; i < B; i++) { if (b >= 19) hole = fmaxf(hole, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("balance: fade-in difference between left and right", rise, .01);
	check("balance: shift during the fade-out, dB", fall, 10);
	check("cut-off near the block end, channels out of phase: jump (the wave itself 0.02)", hole, .021);
}
/* The balance was moved: the volume changes in one channel. The other one must stay as it is. */
static void one_channel_volume(void)
{
	float kept = 0, jump = 0;
	for (int k = 0; k < 8; k++) for (float u = .3f; u < 1.6f; u += .2f) {
		float prev = 0;
		reset(); srand(k);
		for (int i = 0; i < 24 * B; i++) {
			float x = .3f * sinf(i * .05f + k) + .01f * (rand() / (float)RAND_MAX - .5f), y = .25f * sinf(i * .043f + 2 * k) + .01f * (rand() / (float)RAND_MAX - .5f);
			L[i] = x; R[i] = y * (i >= 20 * B ? u : 1);
		}
		for (int b = 0; b < 24; b++) {
			block(L + b * B, R + b * B, B);
			for (int i = 0; i < B; i++) {
				if (b >= 18) { kept = fmaxf(kept, fabsf(ob[0][i] - L[b * B + i])); jump = fmaxf(jump, fabsf(ob[1][i] - prev)); }
				prev = ob[1][i];
			}
		}
	}
	check("volume change in one channel: change of the other one", kept, .03);
	check("volume change in one channel: jump in it (the wave itself 0.02)", jump, .035);
}
/* EasyEffects wakes up: sound starts on the left at the end of a block, on the right 20 samples later, in the next one */
static void wake_together(void)
{
	int first[2] = { -1, -1 };
	reset(); F.hold = 1; now_ns += 5000000000LL;
	for (int i = 0; i < 12 * B; i++) { L[i] = i >= B - 10 ? .4f * cosf(i * .05f) : 0; R[i] = i >= B + 10 ? .4f * cosf(i * .05f) : 0; }
	for (int b = 0; b < 12; b++) {
		block(L + b * B, R + b * B, B); F.awake = 1;
		for (int c = 0; c < 2; c++) for (int i = 0; i < B; i++) if (first[c] < 0 && fabsf(ob[c][i]) > .01f) first[c] = b * B + i;
	}
	check("EasyEffects waking up: one channel ahead of the other, ms", fabsf((float)first[0] - first[1]) / 48, 2);
}
/* After 10 s of silence EasyEffects disconnects its effects and connects them 0.1 s after the sound is back: the graph gets
 * another driver. Only what comes a block or two later is heard, and it has to start with a fade-in. */
static void effects_connected_late(void)
{
	enum { INPUT = 1, DEVICE, MIC };
	static const int size[] = { 128, 256, 1024, 2048 }, ms[] = { -20, 0, 10, 40, 90 };
	float jump = 0, change = 0, early = 0;
	/* The clock of the device takes over in block `at`, the input itself is linked `ms` later (or before the filter has
	 * seen the new clock), sound gets through up to 15 ms after that. It must begin quietly, whenever that is. */
	for (int s = 0; s < 4; s++) for (int g = 0; g < 5; g++) for (int at = 1; at < 9; at++) for (int slept = 0; slept < 2; slept++) {
		int n = size[s], b, i, wire = SPA_MAX(at + (ms[g] * 48 + n - 1) / n, 1), open, last = SPA_MAX(wire, at) + (JOIN + RISE) / n + 3;
		float prev = 0;
		reset(); F.hold = 1; F.sink = F.driver = INPUT; now_ns += 20000000000LL;
		if (!slept) {   /* the output was switched while music played; a level meter had been opened before */
			F.driver = DEVICE;
			for (b = 0; b < 9; b++) { sine(L, n, .4f, .05f, b * n); if (b == 6) F.wired++; block(L, L, n); }
			F.driver = INPUT;
		}
		open = SPA_MAX(wire, at) + 15 * 48 / n;
		for (b = 0; b <= last; b++) {
			for (i = 0; i < n; i++) L[i] = .4f * cosf((b * n + i) * .007f);
			if (b == at) F.driver = DEVICE;
			if (b == wire) F.wired += 2;
			block(L, L, n);
			if (b == open) early = fmaxf(early, fabsf(ob[0][0]));
			for (i = 0; i < n; i++) { if (b >= open) jump = fmaxf(jump, fabsf(ob[0][i] - prev)); prev = b >= open ? ob[0][i] : 0; }
		}
		for (i = 0; i < n; i++) change = fmaxf(change, fabsf(ob[0][i] - L[i]));
	}
	check("effects connected late: jump (the wave itself 0.003)", jump, .01);
	check("effects connected late: sound before they are ready", early, 0);
	check("effects connected late: change of the sound after the fade-in", change, 1e-6);
	/* the link was never seen: the sound must not stay away for long */
	change = 0;
	reset(); F.hold = 1; F.sink = F.driver = INPUT; now_ns += 20000000000LL;
	sine(L, 20 * B, .4f, .05f, 0);
	for (int b = 0; b < 20; b++) { if (b == 5) F.driver = DEVICE; block(L + b * B, L + b * B, B); }
	for (int i = 0; i < B; i++) change = fmaxf(change, fabsf(ob[0][i] - L[19 * B + i]));
	check("effects connected late, unnoticed: change of the sound 0.3 s later", change, 1e-6);
	/* The driver changes in the middle of music, soon after waking or later: a microphone was opened. Links are made from
	 * the output: a level meter was opened. Nothing may be heard of either. */
	change = 0;
	for (int hold = 0; hold < 2; hold++) for (int first = 1; first < 6; first++) {
		reset(); F.hold = hold; F.sink = hold ? INPUT : DEVICE; F.driver = DEVICE; now_ns += 20000000000LL;
		sine(L, 64 * B, .4f, .05f, 0);
		for (int b = 0; b < 60; b++) {
			if (b == first * first + 6) F.driver = MIC;
			if (b == first * first + 8) F.wired++;
			if (b == first * first + 12) F.driver = DEVICE;
			block(L + b * B, L + b * B, B);
			if (b > 6) for (int i = 0; i < B; i++) change = fmaxf(change, fabsf(ob[0][i] - L[b * B + i]));
		}
	}
	check("another driver in the middle of music: change", change, 1e-6);
	/* a seek, or a leftover of the old sound that is cut off, while the sound is still held back: it must not come in early */
	early = 0;
	for (int k = 0; k < 16; k++) {
		reset(); F.hold = 1; F.sink = F.driver = INPUT; now_ns += 20000000000LL;
		for (int i = 0; i < 3 * B; i++) L[i] = i < (k < 8 ? B + k % 2 * B : B + k * 90) ? .4f * sinf(i * .05f) : k < 8 ? .4f * cosf(i * .031f + k) : .001f * sinf(i * .031f);
		for (int b = 0; b < 3; b++) { block(L + b * B, L + b * B, B); early = fmaxf(early, peak(ob[0], B)); }
	}
	check("a seek while EasyEffects wakes up: sound before it is ready", early, 0);
}
/* EasyEffects is ready: another program was playing silence, or everything slept but the effects stayed connected.
 * Nothing of the sound may be lost then. */
static void wake_not_needed(void)
{
	float d = 0;
	for (int i = 0; i < 4 * B; i++) L[i] = .4f * sinf(i * .05f) * expf(-i / 2000.f);
	for (int slept = 0; slept < 2; slept++) {
	reset(); F.hold = 1; now_ns += 5000000000LL;
	for (int b = 0; b < 600; b++) block(Z, Z, B);
	if (slept) now_ns += 5000000000LL;
	for (int b = 0; b < 4; b++) { block(L + b * B, L + b * B, B); for (int i = b ? 0 : 60; i < B; i++) d = fmaxf(d, fabsf(ob[0][i] - L[b * B + i])); }
	}
	check("EasyEffects is ready: change of a short sound", d, 1e-6);
}
/* The volume has to change evenly. If it goes in steps of a few samples, a clean bass gets a faint whistle. */
static void even_curve(void)
{
	float worst = 0, p[3] = { 0 };
	reset();
	for (int b = 0, t = 0; b < 40; b++) {
		for (int i = 0; i < B; i++, t++) L[i] = b >= 12 && b < 20 ? 0 : (b < 30 ? .4f : .3f) * cosf(t * .0072f);
		block(L, L, B);
		for (int i = 0; i < B; i++) {
			float bend = fabsf(ob[0][i] - 3 * p[0] + 3 * p[1] - p[2]);
			if (i > 100 && b > 10) worst = fmaxf(worst, bend);
			p[2] = p[1]; p[1] = p[0]; p[0] = ob[0][i];
		}
	}
	check("fade-out, fade-in and volume step of a bass: unevenness, millionths", worst * 1e6f, 100);
}
/* Short pulses with exact zeros in between (simple synths, beeps): the tail must not amplify them */
static void pulses(void)
{
	static const int period[] = { 48, 69, 109, 240, 480 };
	float worst = 0;
	for (int k = 0; k < 5; k++) for (int part = 2; part <= 16; part *= 2) {
		int w = period[k] / part, t = 0;
		reset();
		for (int b = 0; b < 40; b++) {
			for (int i = 0; i < B; i++, t++) L[i] = t % period[k] < w ? .1f * sinf((float)M_PI * (t % period[k] + .5f) / w) : 0;
			block(L, L, B); worst = fmaxf(worst, peak(ob[0], B));
		}
	}
	check("pulses with zeros in between: peak (input 0.1)", worst, .13);
}
/* The same after the first moments: such gaps are part of the sound. It must pass untouched, and a fade-out for every
 * gap would also overload the audio thread. A pause after that is still a pause, and so is one a second later. */
static void pulses_pass(void)
{
	static const int period[] = { 48, 69, 109, 240, 480 }, size[] = { 128, 256, 1024, 2048 };
	float d = 0, j = 0, prev = 0;
	for (int k = 0; k < 5; k++) for (int s = 0; s < 4; s++) for (int part = 3; part <= 12; part *= 2) {
		int n = size[s], w = SPA_MIN(period[k] / part, period[k] - 36), t = 0;
		reset();
		for (int b = 0; b < 48000 / n; b++) {
			for (int i = 0; i < n; i++, t++) {      /* the right channel: square pulses, in another phase */
				L[i] = t % period[k] < w ? .1f * sinf((float)M_PI * (t % period[k] + .5f) / w) : 0;
				R[i] = (t + 7) % (period[k] + 1) < w ? .1f : 0;
			}
			block(L, R, n);
			if (t > 24000) for (int i = 0; i < n; i++) d = fmaxf(d, fmaxf(fabsf(ob[0][i] - L[i]), fabsf(ob[1][i] - R[i])));
		}
		for (int b = 0; b < 40 * B / n; b++) {
			for (int i = 0; i < n; i++, t++) L[i] = b * n < 20 * B ? .5f * sinf(t * .05f) : 0;
			block(L, L, n);
			for (int i = 0; i < n; i++) { if (b * n >= 18 * B) j = fmaxf(j, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("pulses with zeros in between, after 0.5 s: change", d, 0);
	check("a pause after the pulses: jump (the wave itself 0.025)", j, .03);
}
/* A program that cannot keep up puts silence between its own buffers, not on the block boundaries of the graph. Those
 * gaps cut the wave in the middle: they are breaks, not pulses, however often they come. */
static void stutter(void)
{
	static const int buf[] = { 441, 480, 512, 1024 };
	float worst = 0;
	for (int k = 0; k < 4; k++) for (int every = 2; every < 6; every++) {
		float prev = 0;
		int t = 0;
		reset();
		for (int b = 0; b < 60; b++) {
			for (int i = 0; i < B; i++, t++) L[i] = b < 10 || ((t + 37) / buf[k]) % every ? .5f * sinf(t * .05f) : 0;
			block(L, L, B);
			for (int i = 0; i < B; i++) { if (b > 2) worst = fmaxf(worst, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("a program that stutters: jump (the wave itself 0.025)", worst, .1);
}
/* A game asks for a small block: seeks and volume changes must be smoothed there too */
static void small_blocks(void)
{
	static const int size[] = { 32, 64, 128, 256 };
	float worst[2] = { 0 }, row = 0;
	for (int s = 0; s < 4; s++) for (int k = 0; k < 8; k++) for (int seek = 0; seek < 2; seek++) {
		float prev = 0;
		int n = size[s];
		reset(); srand(k);
		for (int i = 0; i < 24 * B; i++)
			L[i] = .4f * sinf(i * .05f + k * .7f + (seek && i >= 20 * B ? 2 : 0)) * (!seek && i >= 20 * B ? .4f : 1) + .002f * (rand() / (float)RAND_MAX - .5f);
		for (int b = 0; b < 24 * B / n; b++) {
			block(L + b * n, L + b * n, n);
			for (int i = 0; i < n; i++) { if (b * n > 18 * B) worst[seek] = fmaxf(worst[seek], fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	/* a program that cannot keep up drops pieces one after another */
	for (int s = 0; s < 4; s++) for (int k = 0; k < 8; k++) {
		float prev = 0, ph = k * .7f;
		int n = size[s];
		reset(); srand(k);
		for (int i = 0; i < 24 * B; i++, ph += .05f) {
			if (i >= 20 * B && i < 22 * B && i % 512 == 0) ph += 2;
			L[i] = .4f * sinf(ph) + .002f * (rand() / (float)RAND_MAX - .5f);
		}
		for (int b = 0; b < 24 * B / n; b++) {
			block(L + b * n, L + b * n, n);
			for (int i = 0; i < n; i++) { if (b * n > 18 * B) row = fmaxf(row, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("blocks of 32-256, a break every 512 samples: jump (the wave itself 0.022)", row, .06);
	check("blocks of 32-256, volume step: jump (the wave itself 0.022)", worst[0], .03);
	check("blocks of 32-256, seek: jump (the wave itself 0.022)", worst[1], .04);
}
/* A click or a drum cropped hard at the start: it must not be taken for resumed music and faded in */
static void cropped_sounds(void)
{
	static const struct { float f, decay; } t[] = { { 1500, .003f }, { 3000, .002f }, { 800, .008f }, { 300, .01f } };
	float lost = 0;
	for (int k = 0; k < 4; k++) {
		float a = 0, b = 0;
		reset(); for (int q = 0; q < 4; q++) block(Z, Z, B);
		for (int i = 0; i < 4 * B; i++) L[i] = .6f * cosf(2 * (float)M_PI * t[k].f * i / RATE) * expf(-i / (t[k].decay * RATE));
		for (int q = 0; q < 4; q++) { block(L + q * B, L + q * B, B); for (int i = 0; i < B; i++) { a += L[q * B + i] * L[q * B + i]; b += ob[0][i] * ob[0][i]; } }
		lost = fmaxf(lost, 10 * log10f(a / (b + 1e-12f)));
	}
	check("short sounds cropped at the start: loss, dB", lost, 8);
}
/* The volume was lowered and a loud hit came in one of the next small blocks: the correction must be over by then */
static void beat_in_next_block(void)
{
	static const int size[] = { 128, 256, 512 };
	float worst = 0;
	for (int s = 0; s < 3; s++) for (int d = 1; d < 900; d += 60) {
		int n = size[s];
		reset();
		for (int i = 0; i < 24 * B; i++) L[i] = sinf(i * .05f) * (i < 20 * B ? .3f : i < 20 * B + d ? .075f : .3f);
		for (int b = 0; b < 24 * B / n; b++) { block(L + b * n, L + b * n, n); worst = fmaxf(worst, peak(ob[0], n)); }
	}
	check("small blocks, hit after lowering the volume: peak (input 0.3)", worst, .3 * 1.3);
}
/* A block is lost right after a sound started: the filling must not bring back what played before the pause */
static void loss_after_start(void)
{
	float back = 0;
	for (int len = 300; len < 1000; len += 100) {
		reset(); play20(); for (int b = 0; b < 6; b++) block(Z, Z, B);
		sine(L, 3 * B, .02f, .11f, 0);
		for (int i = 0; i < B - len; i++) L[i] = 0;
		block(L, L, B); block(NULL, NULL, B); back = fmaxf(back, peak(ob[0], B));
		block(L + 2 * B, L + 2 * B, B); back = fmaxf(back, peak(ob[0], B));
	}
	check("block lost right after a start: old sound (0.5) coming back, peak (new sound 0.02)", back, .03);
}
/* Resume in Spotify: what is left of the old sound is cut in the middle of a wave and the new one starts almost from
 * nothing, inside a block and without exact zeros. */
static void leftover(void)
{
	float worst = 0, heard = 0;
	for (int len = 100; len < 3000; len += 77) for (int k = 0; k < 3; k++) {
		float prev = 0;
		reset(); play20(); for (int b = 0; b < 8; b++) block(Z, Z, B);
		for (int i = 0; i < 6 * B; i++) L[i] = i < len ? .4f * sinf(i * .05f + k * 2 + 1) : .002f * sinf(i * .11f);
		for (int b = 0; b < 6; b++) {
			block(L + b * B, L + b * B, B);
			/* a cut in the last few samples of a block cannot be seen in time */
			if (b == 0 && len < B - 80) heard = fmaxf(heard, peak(ob[0], B));
			for (int i = 0; i < B; i++) { if (len % B < B - 8) worst = fmaxf(worst, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("resume with a leftover of the old sound: jump (the wave itself 0.02)", worst, .1);
	check("a leftover shorter than a block (0.4) is not played: peak (the new sound 0.002)", heard, .003);
}
/* Louder than full scale: program volume above 100%. A pause must be as smooth as at normal volume. */
static void above_full_scale(void)
{
	float worst = 0;
	for (int k = 0; k < 16; k++) {
		float prev = 0;
		reset();
		for (int i = 0; i < 24 * B; i++) L[i] = i < 20 * B ? 3 * sinf(i * .05f + k * .4f) : 0;
		for (int b = 0; b < 24; b++) {
			block(L + b * B, L + b * B, B);
			for (int i = 0; i < B; i++) { if (b >= 18) worst = fmaxf(worst, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("pause at 3 times full scale: jump (the wave itself 0.15)", worst, .16);
}
/* A loud source starts mid-wave on a block boundary over quiet music */
static void second_source(void)
{
	float worst = 0;
	for (int k = 0; k < 8; k++) {
		float prev = 0;
		reset(); srand(k);
		for (int i = 0; i < 22 * B; i++) L[i] = .03f * sinf(i * .05f) + .004f * (rand() / (float)RAND_MAX - .5f) + (i >= 20 * B ? .4f * sinf((i - 20 * B) * .06f + 1 + k * .1f) : 0);
		for (int b = 0; b < 22; b++) {
			block(L + b * B, L + b * B, B);
			for (int i = 0; i < B; i++) { if (b == 20 && i < 480) worst = fmaxf(worst, fabsf(ob[0][i] - prev)); prev = ob[0][i]; }
		}
	}
	check("second source starts mid-wave: jump (the wave itself 0.03)", worst, .06);
}
/* Counters for the log: a loss, a break without silence and a stop are counted, an ordinary pause is not */
static void counters(void)
{
	loss_jump("....00..00000...", B, 0);
	check("ordinary pauses: events logged", F.nlost + F.nend + F.nstall, 0);
	loss_jump("..x...x.x...", B, 0);
	check("three losses: miscount", abs((int)F.nlost - 3) + F.nend + F.nstall, 0);
	loss_jump("...xxxx...", B, 0);
	check("break without silence: miscount", abs((int)F.nend - 1) + F.nlost + F.nstall, 0);
	now_ns += 5000000000LL; block(L, L, B);
	check("stop in the middle of a sound: miscount", abs((int)F.nstall - 1), 0);
}
static int fuzz(int seed)
{
	static float a[MAXN], b[MAXN];
	static const int size[] = { 1, 3, 31, 64, 128, 480, 1024, 2048, 8192 };
	long k, nan = 0;
	srand(seed); reset(); F.hold = seed & 1;
	for (k = 0; k < 6000; k++) {
		int n = size[rand() % 9], m = rand() % 12;
		float g = (rand() % 100) / 100.f;
		F.awake = rand() & 1;
		if (rand() % 40 == 0) now_ns += 3000000000LL;
		for (int i = 0; i < n; i++) {
			a[i] = m == 1 ? 0 : g * sinf(i * .03f + k) + .1f * (rand() / (float)RAND_MAX - .5f);
			b[i] = m == 4 ? 0 : a[i];
			if (m == 5 && rand() % 50 == 0) a[i] = NAN;
			if (m == 6 && rand() % 50 == 0) b[i] = -INFINITY;
			if (m == 7 && i % 60 > 25) a[i] = 0;
			if (m == 8 && i > n - 5) a[i] = b[i] = 0;
		}
		block(m == 0 ? NULL : a, b, n);
		for (int c = 0; c < 2; c++) for (int i = 0; i < n; i++) nan += !isfinite(ob[c][i]);
	}
	printf("random run %d: NaN/Inf in the output %ld\n", seed, nan);
	return nan != 0;
}
/* Two outputs fail, one of them for the third time: each has to be tried again in its own time */
static void retries(void)
{
	struct device d[2] = { { .target = "a", .stereo = -1, .by_format = -1 }, { .target = "b", .stereo = -1, .by_format = -1 } };
	int64_t t = now_ns = 5000 * 1000000000LL;
	double off = 0;
	#define FAILS(i, at) (now_ns = t + (at) * 1000000000LL, strcpy(flt[i].node, d[i].target), flt[i].broken = 1, on_repair(NULL, 0))
	#define SET(at) (off = fmax(off, fabs(timer - 5000 - (at))))
	stderr = fopen("/dev/null", "w");                       /* "removed filter for a" */
	spa_list_init(&devices); spa_list_append(&devices, &d[0].link); spa_list_append(&devices, &d[1].link);
	FAILS(0, 0); SET(5); now_ns = t + 5000000000LL; on_rest(NULL, 0);
	FAILS(0, 5); SET(35); now_ns = t + 35000000000LL; on_rest(NULL, 0);
	FAILS(1, 40); SET(45);
	FAILS(0, 41); SET(45);                                  /* the output b is not to wait for a */
	now_ns = t + 45000000000LL; on_rest(NULL, 0); SET(161);
	off = fmax(off, d[1].resting || !d[0].resting);
	now_ns = t + 161000000000LL; on_rest(NULL, 0);
	FAILS(0, 1000); SET(1005);                              /* it had worked for a long time: start again from 5 s */
	check("two outputs fail: a retry at the wrong time, s", off, .001);
}
int main(int argc, char **argv)
{
	if (argc > 1) return fuzz(atoi(argv[1]));
	silent_channel();
	lost_blocks();
	one_lost_block();
	after_a_loss();
	swelling();
	graph_stopped();
	cut_before_block_end();
	beat_after_step();
	losses();
	balance();
	unrelated_channels();
	one_channel_volume();
	wake_together();
	wake_not_needed(); even_curve();
	effects_connected_late();
	pulses();
	pulses_pass();
	stutter();
	small_blocks();
	leftover();
	cropped_sounds();
	beat_in_next_block();
	loss_after_start();
	above_full_scale();
	second_source();
	counters();
	retries();
	return bad;
}
