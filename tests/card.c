/* Two helpers for tests/isolated.sh, which a file player and a virtual output cannot replace:
 *   card play <file.raw> <on, ms> <off, ms>   a player that really pauses: PipeWire then stops the chain behind it
 *   card out <node name> <file.raw>           an output that drives the graph like a sound card and writes what it gets.
 *                                             It stops when PipeWire stops it, 0.1 s of silence marks that place.
 *   card coded <node name> <file.raw>         the same, but the output also accepts AC3
 * Files: 48000 Hz, stereo, 32-bit float. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#define BLOCK 1024
static struct pw_main_loop *loop;
static struct pw_stream *stream;
static struct spa_source *timer;
static FILE *file;
static float *music, zero[9600];
static size_t frames, at;
static int playing = 1, on_ms, off_ms;

static void set_timer(int64_t first, int64_t every)
{
	struct timespec a = { first / 1000000000, first % 1000000000 }, b = { every / 1000000000, every % 1000000000 };
	pw_loop_update_timer(pw_main_loop_get_loop(loop), timer, &a, &b, false);
}
static void play_process(void *data)
{
	struct pw_buffer *b = pw_stream_dequeue_buffer(stream);
	if (!b) return;
	struct spa_data *d = &b->buffer->datas[0];
	uint32_t i, n = d->maxsize / 8;
	if (b->requested) n = SPA_MIN(n, b->requested);
	for (i = 0; i < n; i++, at = (at + 1) % frames) memcpy((float *)d->data + 2 * i, music + 2 * at, 8);
	d->chunk->offset = 0; d->chunk->stride = 8; d->chunk->size = n * 8;
	pw_stream_queue_buffer(stream, b);
}
static void play_toggle(void *data, uint64_t count)
{
	pw_stream_set_active(stream, playing = !playing);
	set_timer((playing ? on_ms : off_ms) * 1000000LL, 0);
}
static void out_process(void *data)
{
	struct pw_buffer *b;
	while ((b = pw_stream_dequeue_buffer(stream))) {
		struct spa_data *d = &b->buffer->datas[0];
		fwrite(SPA_PTROFF(d->data, d->chunk->offset, void), 1, d->chunk->size, file);
		pw_stream_queue_buffer(stream, b);
	}
}
static void out_tick(void *data, uint64_t count) { if (pw_stream_is_driving(stream)) pw_stream_trigger_process(stream); }
static void out_state(void *data, enum pw_stream_state old, enum pw_stream_state now, const char *error)
{
	int run = now == PW_STREAM_STATE_STREAMING;
	if (!run) fwrite(zero, 8, 4800, file);
	set_timer(run, run ? BLOCK * 1000000000LL / 48000 : 0);
}
static const struct pw_stream_events play_ev = { PW_VERSION_STREAM_EVENTS, .process = play_process };
static const struct pw_stream_events out_ev = { PW_VERSION_STREAM_EVENTS, .process = out_process, .state_changed = out_state };
static void quit(void *data, int sig) { pw_main_loop_quit(loop); }

int main(int argc, char **argv)
{
	uint8_t buf[1024];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
	const struct spa_pod *p[2] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_F32,
		.rate = 48000, .channels = 2, .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR })) };
	int coded = argc == 4 && !strcmp(argv[1], "coded"), out = coded || (argc == 4 && !strcmp(argv[1], "out"));
	struct pw_properties *pr;

	if (!out && argc != 5) return 2;
	pw_init(&argc, &argv);
	loop = pw_main_loop_new(NULL);
	pw_loop_add_signal(pw_main_loop_get_loop(loop), SIGTERM, quit, NULL);
	if (!(file = fopen(argv[out ? 3 : 2], out ? "wb" : "rb"))) return 1;
	if (out) {
		pr = pw_properties_new("media.type", "Audio", "media.class", "Audio/Sink", "node.name", argv[2], "node.autoconnect", "false",
			"audio.channels", "2", "audio.position", "FL,FR", "priority.driver", "9000", "node.latency", SPA_STRINGIFY(BLOCK) "/48000", NULL);
	} else {
		fseek(file, 0, SEEK_END); frames = ftell(file) / 8; rewind(file);
		if (!frames || !(music = malloc(frames * 8)) || fread(music, 8, frames, file) != frames) return 1;
		on_ms = atoi(argv[3]); off_ms = atoi(argv[4]);
		pr = pw_properties_new("media.type", "Audio", "media.category", "Playback", "node.name", "player", NULL);
	}
	if (coded) p[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
		SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_iec958),
		SPA_FORMAT_AUDIO_iec958Codec, SPA_POD_CHOICE_ENUM_Id(3, SPA_AUDIO_IEC958_CODEC_PCM, SPA_AUDIO_IEC958_CODEC_PCM, SPA_AUDIO_IEC958_CODEC_AC3),
		SPA_FORMAT_AUDIO_rate, SPA_POD_Int(48000));
	timer = pw_loop_add_timer(pw_main_loop_get_loop(loop), out ? out_tick : play_toggle, NULL);
	stream = pw_stream_new_simple(pw_main_loop_get_loop(loop), "card", pr, out ? &out_ev : &play_ev, NULL);
	if (!out) set_timer(1500000000LL, 0);
	if (pw_stream_connect(stream, out ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS |
		(out ? PW_STREAM_FLAG_DRIVER : PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_RT_PROCESS), p, 1 + coded) < 0) return 1;
	pw_main_loop_run(loop);
	fclose(file);
	return 0;
}
