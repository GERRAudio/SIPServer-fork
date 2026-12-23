#ifndef __GSTREAMER_API__
#define __GSTREAMER_API__

#include <gst/gst.h>
#include <switch.h>
#define MOD_AES_VERSION_DATE "2026-12-23a"
/* queued-audio diagnostics (aes67 queues / aes67 queuelog), mod_aes67.c */
void aes67_queue_heartbeat(void);
#define DIRECTION_TX 1 << 0
#define DIRECTION_RX 1 << 1

#define IP_ADDR_MAX_LEN 20
#define AUDIO_FMT_STR_LEN 10

#define MAX_IO_CHANNELS 256

#define TS_CONTEXT_NAME_LEN 100
#define SESSION_ID_LEN 20

// necessary idle time (no unscheduled calling) before trim
#define IDLE_THRESHOLD_SEC 60
// to reduce polling overhead
#define IDLE_POLLING_SEC 5
// how often to clear memory by default
#define INTERVAL_MIN 8 * 60L
// 60*24*31 == 31 days
#define MAXMIN 44640
// double-expansion for macros
#define STR(s) #s
#define XSTR(s) STR(s)

typedef enum { L16, L24 } aes67_codec_t;

typedef struct g_stream g_stream_t;

typedef void event_callback_t(gchar *error_msg, g_stream_t *stream);
typedef struct {
	char rx_ip_addr[IP_ADDR_MAX_LEN];
	int rx_port;
	char tx_ip_addr[IP_ADDR_MAX_LEN];
	int tx_port;
	int direction;
	int sample_rate;
	char bit_depth[AUDIO_FMT_STR_LEN];
	int channels;
	aes67_codec_t tx_codec;
	aes67_codec_t rx_codec;
	int codec_ms;
	char *name;
	double ptime_ms;
	GstClock *clock;
	gint synthetic_ptp;
	double rtp_ts_offset;
	char *rtp_iface;
	int rtp_payload_type;
	int rtp_jitbuf_latency;
	gboolean txdrop;
	char *ts_context_name;
	gboolean is_backup_sender;
	int backup_sender_idle_wait_ms;
} pipeline_data_t;

// RX click repair: Dante delivers isolated single-sample spikes with the top bits set
// (seen as -32768 and -16384/-17409 on otherwise silent channels). A sample that deviates from the
// average of its two neighbours by more than RX_CLICK_DEV, while those neighbours agree with each
// other, is a single-sample impulse (energy at ~Nyquist) that mic/intercom audio does not contain.
// The stream is delayed by ONE sample per channel so every sample, including the last one of each
// buffer, is judged with both real neighbours (+20.8 us latency at 48 kHz).
#define RX_CLICK_DEV 8192

struct g_stream {
	GstPipeline *pipeline;
	// Each stream runs its own GMainContext on its own thread: the bus watch and the timers below are attached
	// to it, so once stop_pipeline() has quit the loop and joined the thread no callback can still be running
	// on this stream (with the shared default context, another stream's thread dispatched them).
	GMainContext *context;
	GMainLoop *mainloop;
	GThread *thread;
	event_callback_t *error_cb;
	GSource *rx_stats_src;		// synthetic PTP clock update (update_clock), NULL when not used
	GSource *bus_watch_src;		// pipeline bus watch
	GSource *backup_timer_src;	// backup sender idle check, NULL when not a backup sender
	GMutex clock_lock;			// update_clock() vs use_ptp_clock() on 'clock' / 'rx_stats_src'
	GstClock *ptp_clock_in_use; // PTP clock the pipeline already runs on (re-sync does not restart it)
	volatile gint clock_sync;
	GstClock *clock;
	gint sample_rate;
	char *ts_ctx;
	gboolean pause_backup_sender;
	gboolean txdrop;
	volatile gint pipeline_active; // 0 = stopping/stopped, 1 = active
	volatile gint failed;		   // set on a pipeline ERROR/EOS: the stream is rebuilt on the next call
	int backup_sender_idle_wait_ms;
	gulong deinterleave_signal_id; // added
	guint jitterbuf_signal_id;
	GRecMutex appsrc_mutexes[MAX_IO_CHANNELS]; // One per channel added - self init
	volatile gint pipeline_elements_count;	   // Track elements added to pipeline
	// RX click repair state (written only by the RX streaming thread)
	gint rx_channels;
	gboolean rx_click_primed;			   // delay line valid (reset while repair is switched off)
	gint16 rx_click_prev[MAX_IO_CHANNELS]; // last OUTPUT sample, per channel
	gint16 rx_click_held[MAX_IO_CHANNELS]; // last INPUT sample, not yet output (1-sample delay)
	volatile guint64 rx_clicks_repaired;
};

g_stream_t *create_pipeline(pipeline_data_t *data, event_callback_t *error_cb);
void *start_pipeline(void *data);
void stop_pipeline(g_stream_t *pipeline);
void teardown_mainloop(GMainLoop *loop);
void start_mainloop(GMainLoop *loop);

gboolean push_buffer(g_stream_t *stream, unsigned char *payload, guint len, guint ch_idx, switch_timer_t *timer);
int pull_buffers(g_stream_t *stream, unsigned char *payload, guint buflen, guint ch_idx, switch_timer_t *timer,
				 gchar *session);
gchar *get_rtp_stats(g_stream_t *stream);
void drop_output_buffers(gboolean drop, g_stream_t *stream);
gboolean add_appsink(g_stream_t *stream, guint ch_idx, gchar *session);
gboolean remove_appsink(g_stream_t *stream, guint ch_idx, gchar *session);
void use_ptp_clock(g_stream_t *stream, GstClock *ptp_clock);
void dump_pipeline(GstPipeline *pipe, const char *name);
// void account_pipeline_children(g_stream_t *stream);
// RX click repair on/off for ALL rx streams, applied live (aes67.conf rx-click-repair, default on)
void set_rx_click_repair(gboolean on);
gboolean get_rx_click_repair(void);

void CompactHeaps(void);
void TrimCurrentProcessWorkingSet(void);

BOOL periodic_mem_check(BOOL force);
void deep_clean_gst(void);
void check_pipeline_memory_pressure(g_stream_t *stream);
void flush_all_queues(g_stream_t *stream);

volatile extern BOOL memcheck_active;
void heartbeat_callback(switch_event_t *event);
extern volatile gint interval_min;

#endif /*__GSTREAMER_API__*/
