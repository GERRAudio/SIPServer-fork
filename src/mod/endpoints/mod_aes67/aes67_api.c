#include "aes67_api.h"
#include <gst/app/gstappsink.h>
#include <gst/audio/audio-channels.h>
#include <gst/net/net.h>

#include "aes67_alloc.h"					// allocation tracker and mutex wrappers
volatile G_alloc_counts g_alloc_counts={0}; // debug counters for allocation

#define ELEMENT_NAME_SIZE 30 + SESSION_ID_LEN
#define STR_SIZE 15
#define NAME_ELEMENT(name, element, ch_idx) g_snprintf(name, ELEMENT_NAME_SIZE, "%s-ch%u", element, ch_idx)

#define NAME_SESSION_ELEMENT(name, element, ch_idx, sess_id)                                                           \
	do {                                                                                                               \
		if (sess_id != NULL)                                                                                           \
			g_snprintf(name, ELEMENT_NAME_SIZE, "%s-ch%u-sess%s", element, ch_idx, sess_id);                           \
		else                                                                                                           \
			g_snprintf(name, ELEMENT_NAME_SIZE, "%s-ch%u", element, ch_idx);                                           \
	} while (0)

#define RTP_DEPAY "rx-depay"

#ifdef _WIN32
#define SYNTHETIC_CLOCK_INTERVAL_MS 1000
#else
#define SYNTHETIC_CLOCK_INTERVAL_MS 100
#endif

#define ENABLE_THREADSHARE
#define DEFAULT_CONTEXT_NAME "ts"
#define DEFAULT_CONTEXT_WAIT 10		// ms

#define MAKE_TS_ELEMENT(var, factory, name, context)                                                                   \
	do {                                                                                                               \
		var = AL_gst_element_factory_make(factory, name);                                                              \
		g_object_set(var, "context-wait", DEFAULT_CONTEXT_WAIT, "context", context, NULL);                             \
	} while (0)

typedef struct channel_remap channel_remap_t;

struct channel_remap {
	int channels;
	// map[input channel index] = output channel index;
	int map[MAX_IO_CHANNELS];
};

// Based on gst_rtp_channel_orders in gstrtpchannels.c
channel_remap_t channel_remaps[] = {
	{
		.channels = 5,
		.map = {0, 1, 4, 2, 3},
	},
};

void dump_pipeline(GstPipeline *pipe, const char *name)
{
	char *tmp;

	// .dot dumps are only written when GST_DEBUG_DUMP_DOT_DIR is set: skip the name allocation otherwise
	// (this runs on every state change, pad add and listener join/leave).
	if (!pipe || !g_getenv("GST_DEBUG_DUMP_DOT_DIR")) return;

	// GST_OBJECT_NAME borrows the name; gst_element_get_name() returns a copy that was never freed (leaked on
	// every call: state changes, appsink add/remove, txflow, PTP switch).
	tmp = g_strdup_printf("%s-%s", GST_OBJECT_NAME(pipe), name);
	GST_DEBUG_BIN_TO_DOT_FILE(GST_BIN(pipe), GST_DEBUG_GRAPH_SHOW_ALL, tmp);

	g_free(tmp);
}

static gboolean bus_callback(GstBus *bus, GstMessage *msg, gpointer data)
{
	g_stream_t *stream = (g_stream_t *)data;
	GstElement *pipeline = (GstElement *)stream->pipeline;
	switch (GST_MESSAGE_TYPE(msg)) {

	case GST_MESSAGE_EOS:
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "End of stream\n");
		gst_element_set_state(pipeline, GST_STATE_NULL);
		g_atomic_int_set(&stream->failed, 1); // rebuilt on the next call (take_stream_channel)
		break;

	case GST_MESSAGE_ERROR: {
		gchar *debug = NULL;
		GError *error = NULL;

		gst_message_parse_error(msg, &error, &debug);
		g_free(debug);
		debug = NULL;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error: %s\n", error->message);
		if (stream->error_cb) 
			stream->error_cb(error->message, stream);
		g_error_free(error);

		gst_element_set_state(pipeline, GST_STATE_NULL);
		// The pipeline is dead from here on (it used to stay "active" and silent until a reloadconf):
		// flag it so the next call on this stream rebuilds it.
		g_atomic_int_set(&stream->failed, 1);
		break;
	}
	case GST_MESSAGE_STATE_CHANGED: {
		GstState old, new, pending;
		GstPipeline *pipe = stream->pipeline;
		gst_message_parse_state_changed(msg, &old, &new, &pending);
		if (msg->src == (GstObject *)pipe) {
			gchar *old_state = NULL;
			gchar *new_state = NULL;
			gchar *transition = NULL;
			guint len = 0;
			old_state = g_strdup(gst_element_state_get_name(old));
			new_state = g_strdup(gst_element_state_get_name(new));
			len = (guint)(strlen(old_state) + strlen(new_state) + strlen("_to_") + 5);
			transition = g_malloc0(len);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Pipeline %s changed state from %s to %s\n",
							  GST_OBJECT_NAME(msg->src), old_state, new_state);
			g_snprintf(transition, len, "%s_to_%s", old_state, new_state);
			dump_pipeline(pipe, transition);
			g_free(old_state);		//not counted
			old_state = NULL;
			g_free(new_state);		//not counted
			new_state = NULL;
			g_free(transition);		//not counted
			transition = NULL;
		}
		break;
	}
	default:
		break;
	}

	return TRUE;
}

#ifdef ENABLE_THREADSHARE
static GstCaps *request_pt_map(GstElement *jitterbuffer, guint pt, gpointer user_data)
{
	GstCaps *caps = GST_CAPS(user_data);
	GstCaps *ret = NULL;

	ret = gst_caps_copy(caps); // ownership passes to rtpjitterbuffer, which frees it: not counted
	gst_caps_set_simple(ret, "payload", G_TYPE_INT, pt, NULL);

	return ret;
}

static void destroy_caps(void *data, GClosure G_GNUC_UNUSED *closure)
{
	if (data != NULL) {
		gst_caps_unref(GST_CAPS(data)); // the closure's ref, handed over uncounted
	}
}
#endif

// Module-wide switch read by the probe on every buffer, so `aes67 reloadconf` takes effect on
// running streams without rebuilding pipelines. Default on.
static volatile gint rx_click_repair_on = 1;

void set_rx_click_repair(gboolean on) { g_atomic_int_set(&rx_click_repair_on, on ? 1 : 0); }

gboolean get_rx_click_repair(void) { return g_atomic_int_get(&rx_click_repair_on) ? TRUE : FALSE; }

/*
  RX click repair probe, on the rx capsfilter src pad (interleaved S16LE, rx_channels wide),
  i.e. before deinterleave so one pass covers every endpoint on the stream (operators, phones,
  ASR). Replaces an isolated single-sample impulse (see RX_CLICK_DEV in aes67_api.h) with the
  average of its neighbours. Normal audio, including genuinely clipped audio, changes smoothly
  between samples and is left untouched.

  One-sample delay line per channel: each buffer's last input sample is held back and decided
  when the next buffer supplies its right-hand neighbour, so buffer edges get the same test as
  every other sample (no edge special case). Done in place: output[f] = decide(prev_out,
  input[f-1], input[f]), with input[-1] = the held sample; input[f] is read before it is
  overwritten. Buffer size and timestamps are unchanged; the audio is 1 sample later.
*/
static GstPadProbeReturn rx_click_repair_probe(GstPad *pad, GstPadProbeInfo *info, gpointer userdata)
{
	g_stream_t *stream = (g_stream_t *)userdata;
	GstBuffer *buf;
	GstMapInfo map;
	gint nch;

	if (!stream || !(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER)) return GST_PAD_PROBE_OK;

	if (!g_atomic_int_get(&rx_click_repair_on)) {
		// pass-through (no delay); re-prime the delay line when switched back on
		stream->rx_click_primed = FALSE;
		return GST_PAD_PROBE_OK;
	}

	nch = stream->rx_channels;
	if (nch <= 0 || nch > MAX_IO_CHANNELS) return GST_PAD_PROBE_OK;

	buf = GST_PAD_PROBE_INFO_BUFFER(info);
	if (!buf) return GST_PAD_PROBE_OK;

	buf = gst_buffer_make_writable(buf);
	GST_PAD_PROBE_INFO_DATA(info) = buf;

	if (!gst_buffer_map(buf, &map, GST_MAP_READWRITE)) return GST_PAD_PROBE_OK;
	{
		gint16 *pcm = (gint16 *)map.data;
		gsize frames = map.size / (sizeof(gint16) * (gsize)nch);
		guint64 repaired = 0;

		if (frames > 0 && !stream->rx_click_primed) {
			// first buffer (or repair just switched on): seed the delay line with the first sample,
			// which therefore appears twice - a 1-sample repeat, inaudible
			for (gint c = 0; c < nch; c++) stream->rx_click_prev[c] = stream->rx_click_held[c] = pcm[c];
			stream->rx_click_primed = TRUE;
		}

		for (gint c = 0; c < nch && frames > 0; c++) {
			gint prev = stream->rx_click_prev[c]; // last output sample
			gint cur = stream->rx_click_held[c];  // sample being decided (1 behind the input)
			for (gsize f = 0; f < frames; f++) {
				gint16 *p = &pcm[f * nch + c];
				gint next = *p; // read input before overwriting it with the delayed output
				gint avg = (prev + next) / 2;
				gint dev = ABS(cur - avg);
				gint out = cur;
				if (dev > RX_CLICK_DEV && ABS(prev - next) < dev / 2) {
					out = avg;
					repaired++;
				}
				*p = (gint16)out;
				prev = out;
				cur = next;
			}
			stream->rx_click_prev[c] = (gint16)prev;
			stream->rx_click_held[c] = (gint16)cur;
		}
		if (repaired) stream->rx_clicks_repaired += repaired;
	}
	gst_buffer_unmap(buf, &map);
	return GST_PAD_PROBE_OK;
}

static void deinterleave_pad_added(GstElement *deinterleave, GstPad *pad, gpointer userdata)
{
	g_stream_t *stream = (g_stream_t *)userdata;

	// Check if shutdown is in progress BEFORE any allocations
	if (!stream || !g_atomic_int_get(&stream->pipeline_active)) {
		goto done; // Bail immediately
	}


	GstElement *pipeline = NULL; 
	GstElement *tee = NULL;
	GstPad *tee_sink_pad = NULL;
	gchar name[ELEMENT_NAME_SIZE];
	gchar *pad_name = NULL;
	guint ch_idx;


	pipeline = GST_ELEMENT(AL_gst_element_get_parent(deinterleave));		
	pad_name = AL_gst_pad_get_name(pad);
	if(sscanf(pad_name, "src_%u", &ch_idx) != 1)
	{
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Pad name format unexpected: %s", pad_name);
		goto exit;
	}

	NAME_ELEMENT(name, "tee", ch_idx);
	tee = AL_gst_bin_get_by_name(GST_BIN(pipeline), name); 
	if (!tee) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Tee element not found for %s", name);
		goto exit;
	}
	tee_sink_pad = AL_gst_element_get_static_pad(tee, "sink");
	if (gst_pad_link(pad, tee_sink_pad) != GST_PAD_LINK_OK) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to link deinterleave %s pad in the rx pipeline",
						  pad_name);
	}
	//fall thru
exit:
	dump_pipeline(GST_PIPELINE(pipeline), pad_name);
	DA_gst_object_unref(tee_sink_pad);
	DA_gst_object_unref(GST_OBJECT(tee));
	// setting pipeline state to null here kills audio so just deref the pointer
	DA_gst_object_unref(GST_OBJECT(pipeline));	
	DA_g_free(pad_name);						//counted
done:
	return;
}

gboolean update_clock(gpointer userdata)			//is this a (critical) section?
{
	g_stream_t *stream = (g_stream_t *)userdata;

	if (!stream|| !g_atomic_int_get(&stream->pipeline_active)) {
		goto done_no_unlock;	// Fast path exit
	}


	GstStructure *stats = NULL;
	guint32 rtp_timestamp;
	GstElement *pipeline = NULL;
	GstClockTime internal, external;
	gdouble r_sq;
	GstElement *rtpdepay = NULL;

	// use_ptp_clock() removes this timer and frees stream->clock from another thread: it does so holding
	// clock_lock, so a call already dispatched here either finishes first or then finds the clock gone.
	g_mutex_lock(&stream->clock_lock);
	if (!stream->clock) {
		g_mutex_unlock(&stream->clock_lock);
		return G_SOURCE_REMOVE;
	}

	pipeline = (GstElement *)stream->pipeline;
	rtpdepay = AL_gst_bin_get_by_name(GST_BIN(pipeline), RTP_DEPAY);
	if (!rtpdepay) {
		g_mutex_unlock(&stream->clock_lock);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "rtpdepay not found in pipeline");
		goto done_no_unlock;
	}

	g_object_get(G_OBJECT(rtpdepay), "stats", &stats, NULL);		//allocates
	if (stats) AL_cnt_structs(stats); // accounting: freed with DA_gst_structure_free

	if (gst_structure_get_uint(stats, "timestamp", &rtp_timestamp)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "rtp timestamp in rtpdepay %u\n", rtp_timestamp);

		internal = gst_clock_get_internal_time(stream->clock);
		external = gst_util_uint64_scale(rtp_timestamp, GST_SECOND, stream->sample_rate);

		if (gst_clock_add_observation(stream->clock, internal, external, &r_sq) &&
			!g_atomic_int_get(&stream->clock_sync)) {
			g_atomic_int_set(&stream->clock_sync, 1);

			gst_pipeline_use_clock(GST_PIPELINE(pipeline), stream->clock);
			gst_pipeline_set_clock(GST_PIPELINE(pipeline), stream->clock);
		}
	}

	DA_gst_structure_free(stats);
	DA_gst_object_unref(GST_OBJECT(rtpdepay));
	g_mutex_unlock(&stream->clock_lock);

done_no_unlock:
	return G_SOURCE_CONTINUE;
}

/*
  Creates a new queue and appsink and links them to a new branch (sink pad)
  of the tee in the Rx pipeline. These are associated to a particular session
  calling on an endpoint.
  This allows to accept multiple listeners on single endpoint

  Note: The caller needs to lock the `stream` using `STREAM_READER_LOCK` before
  calling this function and unlock the `stream` using `STREAM_READER_UNLOCK` after
  returning from this function

*/

gboolean add_appsink(g_stream_t *stream, guint ch_idx, gchar *session)
{
	gboolean ret = FALSE;

	if (!stream|| !g_atomic_int_get(&stream->pipeline_active)) {
		goto done_no_unlock;
	
	}
	gchar name[ELEMENT_NAME_SIZE];
	gchar dot_name[ELEMENT_NAME_SIZE + 10];

	GstPad *tee_src_pad = NULL;
	GstPad *queue_sink_pad = NULL;
	GstElement *tee = NULL;
	GstElement *queue = NULL;
	GstElement *appsink = NULL;
	// ownership tracking for the error path
	gboolean appsink_in_bin = FALSE;
	gboolean queue_in_bin = FALSE;
	gboolean counted_in_pipeline = FALSE;


	if ( ch_idx >= MAX_IO_CHANNELS) goto error; //added check

	NAME_ELEMENT(name, "tee", ch_idx);

	GRecMutex *ch_mutex = &stream->appsrc_mutexes[ch_idx];
	g_rec_mutex_lock(ch_mutex); 
	tee = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name);	
	g_rec_mutex_unlock(ch_mutex); 

	if (!tee ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to get %s element in the pipeline\n", name);
		goto error;
	}

	g_rec_mutex_lock(ch_mutex);

	NAME_SESSION_ELEMENT(name, "queue", ch_idx, session);
	queue =  AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name);

	if (queue) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "%s already exists in the pipeline ch: %d, session %s\n",
						  name, ch_idx, session);
		DA_gst_object_unref(GST_OBJECT(queue));
		queue = NULL;
		g_rec_mutex_unlock(ch_mutex);
		goto error;
	}


#ifndef ENABLE_THREADSHARE
	queue = AL_gst_element_factory_make("queue", name);
#else
	MAKE_TS_ELEMENT(queue, "ts-queue", name, stream->ts_ctx);
#endif
	NAME_SESSION_ELEMENT(name, "appsink", ch_idx, session);
	appsink = AL_gst_element_factory_make("appsink", name);
	g_rec_mutex_unlock(ch_mutex);

	if (!queue || !appsink) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to create appsink or queue element for ch: %d, session %s", ch_idx, session);
		goto error;
	}
	//check if pipeline is still active
	if (!g_atomic_int_get(&stream->pipeline_active)) {
		// Clean up all allocated objects
		DA_gst_object_unref(GST_OBJECT(tee_src_pad));
		DA_gst_object_unref(queue_sink_pad);
		DA_gst_object_unref(GST_OBJECT(appsink));
		DA_gst_object_unref(GST_OBJECT(queue));
		DA_gst_object_unref(GST_OBJECT(tee));
		goto done_no_unlock;
	}

	g_rec_mutex_lock(ch_mutex);
	// Check AGAIN while holding lock
	if (!g_atomic_int_get(&stream->pipeline_active)) {
		g_rec_mutex_unlock(ch_mutex);
		DA_gst_object_unref(GST_OBJECT(appsink));
		DA_gst_object_unref(GST_OBJECT(queue));
		DA_gst_object_unref(GST_OBJECT(tee));
		goto done_no_unlock;
	}

	// max-buffers 2: the threadshare queue can hand over two 20 ms buffers at once (context batching, network
	// jitter); with room for only one, the older was dropped - an audible gap. Reads are not slowed by this.
	g_object_set(appsink, "emit-signals", FALSE, "sync", FALSE, "async", FALSE, "drop", TRUE, "max-buffers", 2,
				 "enable-last-sample", FALSE, NULL);

	gboolean retval = gst_bin_add(GST_BIN(stream->pipeline), appsink);


	if (!retval) {
		g_rec_mutex_unlock(ch_mutex);
		// A floating element that gst_bin_add() rejects is sunk and unreffed (destroyed) by GStreamer itself:
		// unreffing it again here was a double free.
		DA_NoNulling_dec_objs(GST_OBJECT(appsink)); // accounting only
		appsink = NULL;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to add appsink to the pipeline ch: %d, session: %s", ch_idx, session);
		goto error;
	}
	appsink_in_bin = TRUE; // the bin owns appsink now

	retval = gst_bin_add(GST_BIN(stream->pipeline), queue);
	g_rec_mutex_unlock(ch_mutex);

	if (!retval) {
		DA_NoNulling_dec_objs(GST_OBJECT(queue)); // destroyed by gst_bin_add() (see above) - accounting only
		queue = NULL;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to add queue to the pipeline ch: %d, session: %s", ch_idx, session);
		goto error;
	}
	queue_in_bin = TRUE; // the bin owns queue now

	if (!gst_element_link(queue, appsink)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to link appsink and queue ch: %d, session: %s",
						  ch_idx, session);
		goto error;
	}
	// Both queue and appsink were successfully added to pipeline
	// These were allocated via AL_ wrappers, so increment counter:
	g_atomic_int_add(&stream->pipeline_elements_count, 2);
	counted_in_pipeline = TRUE;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					  "ADD_APPSINK: ch=%d session=%s, pipeline_active=%d, elem_count=%d\n", ch_idx, session,
					  g_atomic_int_get(&stream->pipeline_active), g_atomic_int_get(&stream->pipeline_elements_count));

	if (!(tee_src_pad = AL_gst_element_request_pad_simple(tee, "src_%u"))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to get src pad from the tee element ch: %d, session: %s", ch_idx, session);
		goto error;
	}

	if (!(queue_sink_pad = AL_gst_element_get_static_pad(queue, "sink"))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to get sink pad from the queue element ch: %d, session: %s", ch_idx, session);
		goto error;
	}

	if (!gst_element_sync_state_with_parent(queue)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to sync queue state with pipeline. ch: %d, session: %s", ch_idx, session);
		goto error;
	}

	if (!gst_element_sync_state_with_parent(appsink)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to sync appsink state with pipeline. ch: %d, session: %s", ch_idx, session);
		goto error;
	}

	if (GST_PAD_LINK_OK != (gst_pad_link(tee_src_pad, queue_sink_pad))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to link the queue and tee. ch: %d, session: %s",
						  ch_idx, session);
		goto error;
	}

	g_snprintf(dot_name, ELEMENT_NAME_SIZE + 10, "%s-add", name);
	dump_pipeline(GST_PIPELINE(stream->pipeline), dot_name);

// fall thru
	ret = TRUE;

	DA_gst_object_unref(GST_OBJECT(tee_src_pad));
	DA_gst_object_unref(queue_sink_pad);
	// tee came from gst_bin_get_by_name() (a full reference): release it. Only adjusting the counter here
	// leaked one tee reference per listener join, so the tees were never freed with the pipeline.
	DA_gst_object_unref(GST_OBJECT(tee));
	//  accounting: queue and appsink are owned by the bin
	DA_NoNulling_dec_objs(GST_OBJECT(queue));
	DA_NoNulling_dec_objs(GST_OBJECT(appsink));
	return ret;

error:
	if (tee_src_pad) {
		// requested from the tee but the branch was not completed: give the request pad back
		if (tee) gst_element_release_request_pad(tee, tee_src_pad);
		DA_gst_object_unref(tee_src_pad);
	}
	DA_gst_object_unref(queue_sink_pad);
	// Elements already handed to the bin are owned by it: take them out again (which frees them) instead of
	// unreffing them - unreffing a bin-owned element left a dangling pointer in the pipeline.
	if (queue_in_bin) {
		gst_element_set_state(queue, GST_STATE_NULL);
		gst_bin_remove(GST_BIN(stream->pipeline), queue);
		DA_NoNulling_dec_objs(GST_OBJECT(queue)); // accounting
		queue = NULL;
	}
	if (appsink_in_bin) {
		gst_element_set_state(appsink, GST_STATE_NULL);
		gst_bin_remove(GST_BIN(stream->pipeline), appsink);
		DA_NoNulling_dec_objs(GST_OBJECT(appsink)); // accounting
		appsink = NULL;
	}
	if (counted_in_pipeline) g_atomic_int_add(&stream->pipeline_elements_count, -2);
	DA_gst_object_unref(GST_OBJECT(appsink)); // still floating (never added): ours to free
	DA_gst_object_unref(GST_OBJECT(queue));
	DA_gst_object_unref(GST_OBJECT(tee));
done_no_unlock:
	return ret;
}

/*
  Unlinks a session's associated queue and appsink from the tee and removes them
  from the Rx pipeline.

  Note: The caller needs to lock the `stream` using `STREAM_READER_LOCK` before
  calling this function and unlock the `stream` using `STREAM_READER_UNLOCK` after
  returning from this function

*/

gboolean remove_appsink(g_stream_t *stream, guint ch_idx, gchar *session)
{
	gboolean ret = FALSE;
	GstElement *queue = NULL;
	GstElement *appsink_element = NULL;
	GstElement *tee = NULL;
	GstPad *tee_src_pad = NULL;
	GstPad *queue_sink_pad = NULL;

	if (!stream || ch_idx >= MAX_IO_CHANNELS) 
		goto done_no_unlock;
	if (!g_atomic_int_get(&stream->pipeline_active)) { 
		goto done_no_unlock; 
	}

	gchar name[ELEMENT_NAME_SIZE];
	gchar dot_name[ELEMENT_NAME_SIZE + 10];



	/*
	 * tee -> queue -> appsink
	 *
	 * We unlink the tee and queue first and then remove the queue and
	 * appsink.
	 */

	GRecMutex *ch_mutex = &stream->appsrc_mutexes[ch_idx];
	g_rec_mutex_lock(ch_mutex); 

	NAME_SESSION_ELEMENT(name, "queue", ch_idx, session);
	queue = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name);
	g_rec_mutex_unlock(ch_mutex);

	if (!queue ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to find %s in the pipeline\n", name);
		goto exit;
	}

	g_rec_mutex_lock(ch_mutex);
	NAME_ELEMENT(name, "tee", ch_idx);
	tee = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name);		//tees deallocated by pipline
	g_rec_mutex_unlock(ch_mutex);

	if (!tee ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to find %s in the pipeline\n", name);
		goto exit;
	}

	g_rec_mutex_lock(ch_mutex);
	if (!(queue_sink_pad = AL_gst_element_get_static_pad(queue, "sink"))) {
		g_rec_mutex_unlock(ch_mutex);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to get sink pad from the queue element ch: %d, session: %s", ch_idx, session);
		goto exit;
	}

	if (!(tee_src_pad = AL_gst_pad_get_peer(queue_sink_pad))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to get src pad from the tee element ch: %d, session: %s", ch_idx, session);
		g_rec_mutex_unlock(ch_mutex);
		goto exit;
	}
	g_rec_mutex_unlock(ch_mutex);


	if (!gst_pad_unlink(tee_src_pad, queue_sink_pad)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to unlink tee and queue ch: %d, session: %s",
						  ch_idx, session);
	}

	// Drain pending samples from appsink BEFORE bin_remove to avoid races. The branch is already unlinked and
	// flushed, so nothing new can arrive: take only what is queued (a 100 ms wait here always ran to the end,
	// at every hangup, while holding the channel, endpoint and stream locks).
	GstSample *sample = NULL;
	GstClockTime timeout = 0;
	int removed = 0;

	g_rec_mutex_lock(ch_mutex);
	NAME_SESSION_ELEMENT(name, "appsink", ch_idx, session);
	appsink_element = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name); // released with DA_ below


	if (appsink_element) {
		gst_element_send_event(appsink_element, gst_event_new_flush_start());
		gst_element_send_event(appsink_element, gst_event_new_flush_stop(TRUE));
		while (!gst_app_sink_is_eos(GST_APP_SINK(appsink_element))) {
			sample = gst_app_sink_try_pull_sample(GST_APP_SINK(appsink_element), timeout);
			if (sample) {
				AL_cnt_samples(sample); // accounting: freed with DA_ below
				DA_gst_sample_unref(sample);
				sample = NULL;
			} else {
				break; // No more samples or timeout
			}
		}
		// Force appsink to NULL state safely
		gst_element_set_state(appsink_element, GST_STATE_NULL);
		DA_gst_object_unref(appsink_element);
		appsink_element = NULL;
	}


	gst_element_release_request_pad(tee, tee_src_pad);

	NAME_SESSION_ELEMENT(name, "appsink", ch_idx, session);
	appsink_element = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), name);
	g_rec_mutex_unlock(ch_mutex);

	if (!appsink_element ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to find %s in the pipeline\n", name);
		goto exit;
	}

	gst_element_unlink(queue, appsink_element);
	g_rec_mutex_lock(ch_mutex);
	if (!gst_bin_remove(GST_BIN(stream->pipeline), queue)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
        "Failed to remove queue from the pipeline ch: %d, session: %s", ch_idx, session);
	} else {
		removed++;
	}
	g_rec_mutex_unlock(ch_mutex);

	if (queue) 
		gst_element_set_state(queue, GST_STATE_NULL);
	if (appsink_element) 
		gst_element_set_state(appsink_element, GST_STATE_NULL);


	g_rec_mutex_lock(ch_mutex);
	if (!gst_bin_remove(GST_BIN(stream->pipeline), appsink_element)) { // non fatal //check mutex
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "Failed to remove appsink from the pipeline ch: %d, session: %s", ch_idx, session);
	} else {
		removed++;
	}
	g_rec_mutex_unlock(ch_mutex);

	// Only what actually left the bin (an element still in it is counted until the pipeline goes)
	g_atomic_int_add(&stream->pipeline_elements_count, -removed);

	g_snprintf(dot_name, ELEMENT_NAME_SIZE + 10, "%s-del", name);
	dump_pipeline(GST_PIPELINE(stream->pipeline), dot_name);			//for info only

	ret = TRUE;

exit:
	DA_gst_object_unref(tee_src_pad);
	DA_gst_object_unref(queue_sink_pad);
	DA_gst_object_unref(GST_OBJECT(appsink_element));
	DA_gst_object_unref(GST_OBJECT(queue));
	DA_gst_object_unref(GST_OBJECT(tee));
done_no_unlock:
	return ret;
}

static gboolean backup_sender_timeout_cb(gpointer userdata)
{
	gboolean retval = TRUE;
	g_stream_t *stream = (g_stream_t *)userdata;

    if (!g_atomic_int_get(&stream->pipeline_active)) {
		retval = G_SOURCE_CONTINUE; // Shutdown in progress
		goto done_no_unlock;
		
	}

	GstElement *fakesink = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), "tx-monitor-fakesink");
	GstClock *clock = NULL;
	GstBuffer *buffer = NULL;
	GstSample *last_sample = NULL;
	GstNetAddressMeta *meta = NULL;

	GSocketAddress *sock_addr = NULL;
	gchar *host = NULL;

	if (fakesink) {
		clock = AL_gst_element_get_clock(fakesink);
		if (!clock) {
			//switch_log_printf(...);
			DA_gst_object_unref(GST_OBJECT(GST_OBJECT(fakesink))); // added
			retval = G_SOURCE_CONTINUE;
			goto done_no_unlock;
		} 

		if (clock) {
			// pipeline in PLAYING state
			GstClockTime current_time = gst_clock_get_time(clock);
			GstClockTime delta;
			GstClockTime timestamp;

			GstClockTime max_delta = stream->backup_sender_idle_wait_ms * GST_MSECOND;

			g_object_get(G_OBJECT(fakesink), "last-sample", &last_sample, NULL);	//allocates!
							
			if (!last_sample) 
				goto exit;
			AL_cnt_samples(last_sample); // accounting

			buffer = gst_sample_get_buffer(last_sample);	//no alloc
			if (!buffer) goto exit;
			timestamp = GST_BUFFER_DTS_OR_PTS(buffer);
			meta = gst_buffer_get_net_address_meta(buffer);

			// the sender address is only used for logging: a buffer without it must not crash the timer
			sock_addr = meta ? meta->addr : NULL;
			if (sock_addr && G_IS_INET_SOCKET_ADDRESS(sock_addr)) {
				host = g_inet_address_to_string(g_inet_socket_address_get_address(G_INET_SOCKET_ADDRESS(sock_addr))); //allocates!
			} else {
				host = g_strdup("unknown sender");
			}
			/* If the buffer timestamp is after the previous callback or before the next callback
			  we know that new buffers are arriving and so pause our Tx */
			delta = timestamp < current_time ? current_time - timestamp : timestamp - current_time;
			

			if (delta < max_delta && FALSE == stream->pause_backup_sender) {
				stream->pause_backup_sender = TRUE;

				drop_output_buffers(TRUE, stream);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
								  "got buffer from %s. Paused the backup sender\n", host);
			} else if (delta >= max_delta && TRUE == stream->pause_backup_sender) {
				stream->pause_backup_sender = FALSE;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
								  "Time since last-sample from %s - %" GST_TIME_FORMAT ". Resuming the backup sender\n",
								  host, GST_TIME_ARGS(delta));

				// Stop dropping Tx buffers only if the if 'txdrop' is FALSE,
				// in other words if 'txflow' is set to ON by the user
				if (FALSE == stream->txdrop)
					drop_output_buffers(FALSE, stream);
				else
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
									  "txflow is off, continuing to drop the buffers\n");
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "got last-sample from %s\n", host);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
								  "delta - %" GST_TIME_FORMAT "; current time - %" GST_TIME_FORMAT
								  "; last-sample timestamp - %" GST_TIME_FORMAT "\n",
								  GST_TIME_ARGS(delta), GST_TIME_ARGS(current_time), GST_TIME_ARGS(timestamp));
			}


			DA_gst_sample_unref(last_sample);
			last_sample = NULL;

			DA_gst_object_unref(GST_OBJECT(clock));
			clock = NULL;

		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Clock not available, pipeline is not PLAYING\n");
		}
		DA_gst_object_unref(GST_OBJECT(fakesink));
		fakesink = NULL;

	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Could not find fakesink the stream\n");
	}

exit:
	DA_gst_sample_unref(last_sample);
	DA_gst_object_unref(GST_OBJECT(clock));
	DA_gst_object_unref(GST_OBJECT(fakesink));
	g_free(host);			//not counted

done_no_unlock:
	return retval;
}

// Timer on the stream's own main context. The returned reference is kept in the stream and released with
// destroy_source().
static GSource *attach_stream_timeout(g_stream_t *stream, guint interval_ms, GSourceFunc func)
{
	GSource *src = g_timeout_source_new(interval_ms);
	g_source_set_callback(src, func, stream, NULL);
	g_source_attach(src, stream->context);
	return src;
}

static gboolean quit_mainloop_cb(gpointer loop)
{
	g_main_loop_quit((GMainLoop *)loop);
	return G_SOURCE_REMOVE;
}

static void destroy_source(GSource **src)
{
	if (src && *src) {
		g_source_destroy(*src);
		g_source_unref(*src);
		*src = NULL;
	}
}

g_stream_t *create_pipeline(pipeline_data_t *data, event_callback_t *error_cb)
{
	GstBus *bus = NULL;
	GstElement *pipeline = NULL;
	GstElement *rtp_pay = NULL;
	GstElement *rtpdepay = NULL;
	GstElement *rtpjitbuf = NULL;
	char *pipeline_name = NULL;
	// Tracks whether the TX element set (tx_valve/capsfilter/tx_audioconv/rtp_pay/
	// udpsink) has already been transferred to the bin via gst_bin_add_many(). Once
	// TRUE, the bin is the sole owner of rtp_pay - the outer `error:` label must not
	// gst_object_unref() it again after the pipeline itself has already been torn
	// down (that would be a use-after-free on an element the bin already freed).
	gboolean tx_added_to_bin = FALSE;

	// init entire structure
	g_stream_t *stream = g_new0(g_stream_t, 1);
	// Initialize the counter used for deallocation in stop pipeline
	g_atomic_int_set(&stream->pipeline_elements_count, 0);
	stream->context = g_main_context_new(); // this stream's bus watch and timers run here (see aes67_api.h)
	g_mutex_init(&stream->clock_lock);

	char fixed_name[25] = {"pipeline"};
	char *ts_ctx = DEFAULT_CONTEXT_NAME;


	if (data->name)
		pipeline_name = data->name;
	else
		pipeline_name = fixed_name;

	if (0 != strlen(data->ts_context_name)) 
		ts_ctx = data->ts_context_name;

	stream->ts_ctx = ts_ctx;
	pipeline = AL_gst_pipeline_new(pipeline_name); // counted; handed to the stream at exit:		// allocates memory!
	if (!pipeline) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create the pipeline\n");
		goto error;
	}
	stream->pipeline_active = 0; // Start inactive

	if (data->direction & DIRECTION_RX) {
		GstElement *udp_source = NULL;
		GstElement *deinterleave = NULL;
		GstElement *rx_audioconv = NULL;
		GstElement *capsfilter = NULL;
		GstElement *split = NULL;
		GstElement *tee = NULL;

		GstCaps *udp_caps = NULL;
		GstCaps *rx_caps = NULL;
		// Tracks whether gst_bin_add_many() below has already transferred ownership
		// of udp_source/rtpdepay/rtpjitbuf/rx_audioconv/capsfilter/split/deinterleave
		// to the pipeline. Once TRUE, the bin owns the sole reference to each of
		// these and ddirRX_error must NOT call gst_object_unref() on them again -
		// doing so over-releases a live, bin-owned element and leaves a dangling
		// pointer in the bin's child list (crashes later when something walks it,
		// e.g. flush_all_queues()/check_pipeline_memory_pressure() during a memory
		// cleanup pass, or pipeline teardown at the outer `error:` label).
		gboolean rx_added_to_bin = FALSE;

#ifndef ENABLE_THREADSHARE
		udp_source = AL_gst_element_factory_make("udpsrc", "rx-src");
#else
		MAKE_TS_ELEMENT(udp_source, "ts-udpsrc", "rx-src", ts_ctx);
#endif
		g_object_set(udp_source, "buffer-size", 1048576, NULL);

		if (data->rx_codec == L16) {
			rtpdepay = AL_gst_element_factory_make("rtpL16depay", RTP_DEPAY);
			udp_caps = AL_gst_caps_new_simple("application/x-rtp", 
					"clock-rate", G_TYPE_INT, data->sample_rate, 
					"channels",	G_TYPE_INT, data->channels, 
					"channel-order", G_TYPE_STRING, "unpositioned",
					"encoding-name", G_TYPE_STRING, "L16", 
					"media", G_TYPE_STRING, "audio", NULL);
			if (!udp_caps)		{ 
				goto ddirRX_error;
			}
		} else {
			rtpdepay = AL_gst_element_factory_make("rtpL24depay", RTP_DEPAY);
			udp_caps =	AL_gst_caps_new_simple("application/x-rtp", 
			"clock-rate", G_TYPE_INT, data->sample_rate, 
			"channels",	G_TYPE_INT, data->channels, 
			"channel-order", G_TYPE_STRING, "unpositioned",
			"encoding-name", G_TYPE_STRING, "L24", 
			"media", G_TYPE_STRING, "audio", NULL);
			if (!udp_caps) { 
				goto ddirRX_error;
			}
		}

		rtpjitbuf = AL_gst_element_factory_make("rtpjitterbuffer", "rx-jitbuf");

		// TODO: remove after testing
		#ifdef PUTBACKTHISERROR
		stream->jitterbuf_signal_id = g_signal_connect_data(rtpjitbuf, "request-pt-map", G_CALLBACK(request_pt_map), 
			gst_caps_ref(udp_caps),  destroy_caps, 0);
		#endif

		g_object_set(rtpjitbuf, "latency", data->rtp_jitbuf_latency,
			"mode", 0 /* none */, 
			"drop-on-latency", TRUE, // drop late packets
			NULL);

		rx_audioconv = AL_gst_element_factory_make("audioconvert", "rx-aconv");
		g_object_set(rx_audioconv, "dithering", 0 /* none */, NULL);

		capsfilter = AL_gst_element_factory_make("capsfilter", "rx-caps");

		/*Always feed S16LE to the FS*/
		rx_caps = AL_gst_caps_new_simple("audio/x-raw", 
			"channels", G_TYPE_INT, data->channels, 
			"format", G_TYPE_STRING, "S16LE",
			"layout", G_TYPE_STRING, "interleaved",
			 NULL);
		if (!rx_caps) { // error
			DA_gst_caps_unref(udp_caps);
			udp_caps = NULL;
			goto ddirRX_error;
		}
		g_object_set(capsfilter, "caps", rx_caps, NULL);
		DA_gst_caps_unref(rx_caps);
		rx_caps = NULL;

		split = AL_gst_element_factory_make("audiobuffersplit", "rx-split");
		g_object_set(split, "output-buffer-duration", data->codec_ms, 1000, NULL);

		deinterleave = AL_gst_element_factory_make("deinterleave", "rx-deinterleave");

		for (gint ch = 0; ch < data->channels; ch++) {
			gchar name[ELEMENT_NAME_SIZE];

			NAME_ELEMENT(name, "tee", ch);
			tee = gst_element_factory_make("tee", name);		//do not count, since pipeline deallocs

			if (!tee) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "Failed to create tee element in rx pipeline\n");
				continue;
			}
			g_object_set(tee, "allow-not-linked", TRUE, NULL);
			gst_bin_add(GST_BIN(pipeline), tee);
			// The deinterleave will be linked to the tee dynamically
		}

		stream->deinterleave_signal_id =
			g_signal_connect(deinterleave, "pad-added",
			G_CALLBACK(deinterleave_pad_added), stream); 

		g_object_set(udp_source, "address", data->rx_ip_addr, "port", data->rx_port, 
			"multicast-iface", data->rtp_iface,
			"retrieve-sender-address", FALSE, 
			NULL);
		g_object_set(udp_source, "caps", udp_caps, NULL);
		// The closure needs its OWN reference: destroy_caps() unrefs it when the handler is disconnected, and
		// udp_caps itself is unreffed at ddirRX_exit / ddirRX_error. Without this ref the caps were released
		// twice (double free / use-after-free at teardown, or in request_pt_map once the caps were gone).
		if (rtpjitbuf)
			stream->jitterbuf_signal_id = g_signal_connect_data(rtpjitbuf, "request-pt-map", G_CALLBACK(request_pt_map),
																gst_caps_ref(udp_caps), destroy_caps, 0);


		if (!udp_source || !rtpdepay || !rtpjitbuf || !rx_audioconv || !capsfilter || !split || !deinterleave) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create rx elements\n");
			goto ddirRX_error;
		}

		gst_bin_add_many(GST_BIN(pipeline), udp_source, rtpdepay, rtpjitbuf, rx_audioconv, capsfilter, split, deinterleave, NULL);
		g_atomic_int_add(&stream->pipeline_elements_count, 7);
		rx_added_to_bin = TRUE; // bin now owns these - ddirRX_error must not unref them

		if (!gst_element_link_many(udp_source, rtpjitbuf, rtpdepay, split, rx_audioconv, capsfilter, deinterleave, NULL)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to link elements in the rx pipeline");
			goto ddirRX_error;
		}

		// RX click repair on the interleaved S16LE output (probe lives as long as the pad/pipeline)
		stream->rx_channels = data->channels;
		{
			GstPad *caps_src = gst_element_get_static_pad(capsfilter, "src");
			if (caps_src) {
				gst_pad_add_probe(caps_src, GST_PAD_PROBE_TYPE_BUFFER, rx_click_repair_probe, stream, NULL);
				gst_object_unref(caps_src);
			}
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "rx stream %s: click repair %s\n",
						  data->name ? data->name : "?", get_rx_click_repair() ? "on" : "off");


		goto ddirRX_exit;

	ddirRX_error:
		DA_gst_caps_unref(udp_caps); 
		udp_caps = NULL;
		DA_gst_caps_unref(rx_caps); 
		rx_caps = NULL;
		tee = NULL; // always bin-owned as soon as created in the loop above, never ours to free here
		if (rx_added_to_bin) {
			// gst_bin_add_many() already ran: the pipeline is the sole owner of each
			// of these elements now. Do NOT gst_object_unref() them - that would
			// over-release a live, bin-owned element and leave a dangling pointer in
			// the bin's child list. Just correct the debug accounting, exactly like
			// ddirRX_exit does; the bin will free them for real when the pipeline is
			// torn down at the outer `error:` label.
			if (udp_source) DA_NoNulling_dec_objs(udp_source);
			if (rtpdepay) DA_NoNulling_dec_objs(rtpdepay);
			if (rtpjitbuf) DA_NoNulling_dec_objs(rtpjitbuf);
			if (rx_audioconv) DA_NoNulling_dec_objs(rx_audioconv);
			if (capsfilter) DA_NoNulling_dec_objs(capsfilter);
			if (split) DA_NoNulling_dec_objs(split);
			if (deinterleave) DA_NoNulling_dec_objs(deinterleave);
		} else {
			// Failed before gst_bin_add_many() ran: these elements (whichever were
			// successfully created) have no owner yet, so they really do need a
			// real unref here or they leak.
			DA_gst_object_unref(GST_OBJECT(udp_source));
			DA_gst_object_unref(GST_OBJECT(deinterleave));
			DA_gst_object_unref(GST_OBJECT(rx_audioconv));
			DA_gst_object_unref(GST_OBJECT(capsfilter));
			DA_gst_object_unref(GST_OBJECT(split));
			DA_gst_object_unref(GST_OBJECT(rtpjitbuf));
			DA_gst_object_unref(GST_OBJECT(rtpdepay));
		}
		udp_source = NULL;
		deinterleave = NULL;
		rx_audioconv = NULL;
		capsfilter = NULL;
		split = NULL;
		rtpjitbuf = NULL;
		rtpdepay = NULL;
		goto error;

	ddirRX_exit:
		//  accounting
		if (udp_source) DA_NoNulling_dec_objs(udp_source); 
		if (rtpdepay) DA_NoNulling_dec_objs(rtpdepay);
		if (rtpjitbuf) DA_NoNulling_dec_objs(rtpjitbuf);
		if (rx_audioconv) DA_NoNulling_dec_objs(rx_audioconv);
		if (capsfilter) DA_NoNulling_dec_objs(capsfilter);
		if (split) DA_NoNulling_dec_objs(split);
		if (deinterleave) DA_NoNulling_dec_objs(deinterleave);

		DA_gst_caps_unref(udp_caps); 
		udp_caps = NULL;
		DA_gst_caps_unref(rx_caps); 
		rx_caps = NULL;
	}

	if (data->direction & DIRECTION_TX) {
		GstElement *udpsink = NULL;
		GstElement *tx_audioconv = NULL;
		GstElement *audiointerleave = NULL;
		GstElement *capsfilter = NULL;
		GstElement *tx_valve = NULL;
		GstElement *appsrc = NULL;
		GstCaps	*caps = NULL;

		audiointerleave = AL_gst_element_factory_make("audiointerleave", "audiointerleave"); // allocates memory!
		gst_bin_add(GST_BIN(pipeline), audiointerleave);
		g_atomic_int_inc(&stream->pipeline_elements_count); // audiointerleave
		g_object_set(audiointerleave, "start-time-selection", GST_AGGREGATOR_START_TIME_SELECTION_FIRST, NULL);
		g_object_set(audiointerleave, "output-buffer-duration", data->codec_ms * GST_MSECOND, NULL);

		if (data->tx_codec == L16) {
			rtp_pay = AL_gst_element_factory_make("rtpL16pay", "rtp-pay");

		} else {
			rtp_pay = AL_gst_element_factory_make("rtpL24pay", "rtp-pay");
		}
		g_object_set(rtp_pay, "pt", data->rtp_payload_type, NULL);

		if (data->ptime_ms != -1.0) {
			g_object_set(rtp_pay, "max-ptime", (gint64)(data->ptime_ms * 1000000), "min-ptime",
						 (gint64)(data->ptime_ms * 1000000), NULL);
		}

		
		for (gint ch = 0; ch < data->channels; ch++) {
			gchar name[ELEMENT_NAME_SIZE];
			gchar pad_name[STR_SIZE];

			NAME_ELEMENT(name, "appsrc", ch);
			g_snprintf(pad_name, STR_SIZE, "sink_%u", ch);

			appsrc = gst_element_factory_make("appsrc", name);			//do not count - deallocated automatically
			if (!appsrc) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create %s \n", name);
				continue;
			}

			/*Always accept S16LE from the FS*/
			caps = AL_gst_caps_new_simple("audio/x-raw", 
				"rate", G_TYPE_INT, data->sample_rate, 
				"channels", G_TYPE_INT, 1,
				"format", G_TYPE_STRING, "S16LE", 
				"layout", G_TYPE_STRING, "interleaved",
			   "channel-mask", GST_TYPE_BITMASK, (guint64)0, NULL);

			g_object_set(appsrc, "format", GST_FORMAT_TIME, NULL);
			g_object_set(appsrc, "do-timestamp", TRUE, NULL);
			g_object_set(appsrc, "is-live", TRUE, NULL);
			/* Second * 3 allows a little bit of headroom */
			g_object_set(appsrc, "max-bytes", data->codec_ms * data->sample_rate * 2 * 3 / 1000, NULL);
#ifndef AES67_NO_TX_LEAKY
			/* 2026-12-22: without block or leaky-type, max-bytes is only a signal and the queue keeps growing while
			 * the TX side is stalled (memory growth on the server, delay that grows during long calls). Drop the
			 * oldest audio instead, so at most max-bytes (3 frames) waits: GST_APP_LEAKY_TYPE_DOWNSTREAM (GStreamer 1.20+). */
			g_object_set(appsrc, "leaky-type", 2, NULL);
#endif

			g_object_set(appsrc, "caps", caps, NULL);
			DA_gst_caps_unref(caps);
			caps = NULL;
			gst_bin_add(GST_BIN(pipeline), appsrc);

			if (!gst_element_link_pads(appsrc, "src", audiointerleave, pad_name)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "Failed to link pads of %s with audiointerleave\n", name);
				goto ddirTX_error;				// on errors, dealloc of added elemets occurs when pipeline de-allocated
			}
			//do not remove appsrc, it goes when pipeline is torn down
		}

		tx_valve = AL_gst_element_factory_make("valve", "tx-valve");
		g_object_set(tx_valve, "drop", data->txdrop, NULL);

		capsfilter = AL_gst_element_factory_make("capsfilter", "tx-capsf");

		tx_audioconv = AL_gst_element_factory_make("audioconvert", "tx-audioconv");
		g_object_set(tx_audioconv, "dithering", 0 /* none */, NULL);

		udpsink = AL_gst_element_factory_make("udpsink", "tx-sink");

		caps = AL_gst_caps_new_simple("audio/x-raw", 
			"rate", G_TYPE_INT, data->sample_rate, 
			"channels", G_TYPE_INT,  data->channels, 
			"format", G_TYPE_STRING, "S16LE", 
			"layout", G_TYPE_STRING, "interleaved", 
			"channel-mask", GST_TYPE_BITMASK, (guint64)0, 
			NULL);

		g_object_set(capsfilter, "caps", caps, NULL);
		DA_gst_caps_unref(caps);
		caps = NULL;

		g_object_set(udpsink, 
		"host", data->tx_ip_addr, 
		"port", data->tx_port, 
		"multicast-iface", data->rtp_iface,
					 NULL);
		g_object_set(udpsink, "sync", TRUE, "async", FALSE, NULL);
		g_object_set(udpsink, "qos", TRUE, "qos-dscp", 34, NULL);
		g_object_set(udpsink, "processing-deadline", 0 * GST_MSECOND, NULL);
		if (data->is_backup_sender) {
#ifndef _WIN32
			// Disable IP_MULTICAST_LOOP to avoid listening packets from same host
			// For Linux this needs to be set on the sender's side
			g_object_set(udpsink, "loop", FALSE, NULL);
#endif
		}

		if (!audiointerleave || !tx_valve || !tx_audioconv || !rtp_pay || !udpsink) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create tx elements\n");
			goto ddirTX_error;
		}

		gst_bin_add_many(GST_BIN(pipeline), tx_valve, capsfilter, tx_audioconv, rtp_pay, udpsink, NULL);
		g_atomic_int_add(&stream->pipeline_elements_count, 5);
		tx_added_to_bin = TRUE; // bin now owns these (incl. rtp_pay) - do not unref them again

		if (!gst_element_link_many(audiointerleave, tx_valve, capsfilter, tx_audioconv, rtp_pay, udpsink, NULL)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to link elements");
			goto ddirTX_error;
		}


		goto ddirTX_exit;

	ddirTX_error:
		DA_gst_caps_unref(caps);
		caps = NULL;
		// audiointerleave is added to the bin unconditionally right after creation,
		// and any appsrc reaching here was added to the bin inside the loop before
		// its own link check could fail - both are ALWAYS bin-owned by the time we
		// can land here. Never gst_object_unref() them; the bin frees them when the
		// pipeline is torn down at the outer `error:` label.
		if (audiointerleave) DA_NoNulling_dec_objs(audiointerleave);
		audiointerleave = NULL;
		appsrc = NULL; // bin-owned (added to pipeline in loop), not counted, never ours to free here
		if (tx_added_to_bin) {
			// gst_bin_add_many() already ran: tx_valve/capsfilter/tx_audioconv/
			// rtp_pay/udpsink are bin-owned now - accounting only, same reasoning
			// as ddirRX_error above.
			if (udpsink) DA_NoNulling_dec_objs(udpsink);
			if (tx_audioconv) DA_NoNulling_dec_objs(tx_audioconv);
			if (capsfilter) DA_NoNulling_dec_objs(capsfilter);
			if (tx_valve) DA_NoNulling_dec_objs(tx_valve);
			// rtp_pay accounted for by the outer `error:` label
		} else {
			// Failed before gst_bin_add_many() ran: these have no owner yet and
			// really do need a real unref here, or they leak.
			DA_gst_object_unref(GST_OBJECT(udpsink));
			DA_gst_object_unref(GST_OBJECT(tx_audioconv));
			DA_gst_object_unref(GST_OBJECT(capsfilter));
			DA_gst_object_unref(GST_OBJECT(tx_valve));
		}
		udpsink = NULL;
		tx_audioconv = NULL;
		capsfilter = NULL;
		tx_valve = NULL;
		goto error;

	ddirTX_exit:
		//accounting
		DA_NoNulling_dec_objs(GST_OBJECT(udpsink));
		DA_NoNulling_dec_objs(GST_OBJECT(tx_audioconv));
		DA_NoNulling_dec_objs(GST_OBJECT(audiointerleave));
		DA_NoNulling_dec_objs(GST_OBJECT(capsfilter));
		DA_NoNulling_dec_objs(GST_OBJECT(tx_valve));
		// rtp_pay done later
		// appsrc not counted added to pipeline in loop, not counted
	}

	/* if this stream is configured to be a backup sender, we pause our Tx if we find another sender doing Tx
	  on the same multicast address and resume once the remote sender stops
	*/
	GstElement *udpsrc = NULL;
	GstElement *fakesink = NULL;
	GstCaps *caps = NULL;
	// Tracks whether udpsrc/fakesink have already been transferred to the bin via
	// gst_bin_add_many() below - once TRUE, bksnd_error must not unref them again.
	gboolean bksnd_added_to_bin = FALSE;
	if (data->is_backup_sender) {

		/* create a dummy pipeline with `udpsrc ! fakesink` just to receive on udp and read the last-sample from
		 * fakesink */
#ifndef ENABLE_THREADSHARE
		udpsrc = AL_gst_element_factory_make("udpsrc", "tx-monitor-udpsrc");
#else
		MAKE_TS_ELEMENT(udpsrc, "ts-udpsrc", "tx-monitor-udpsrc", ts_ctx);
#endif

		fakesink = AL_gst_element_factory_make("fakesink", "tx-monitor-fakesink");

		if (data->tx_codec == L16) {
				caps =	AL_gst_caps_new_simple("application/x-rtp", 
				"clock-rate", G_TYPE_INT, data->sample_rate, 
				"channels",	G_TYPE_INT, data->channels, 
				"channel-order", G_TYPE_STRING, "unpositioned",
				"encoding-name", G_TYPE_STRING, "L16", 
				"media", G_TYPE_STRING, "audio", NULL);
		} else {
				caps = AL_gst_caps_new_simple("application/x-rtp", 
				"clock-rate", G_TYPE_INT, data->sample_rate, 
				"channels",	G_TYPE_INT, data->channels, 
				"channel-order", G_TYPE_STRING, "unpositioned",
				"encoding-name", G_TYPE_STRING, "L24", 
				"media", G_TYPE_STRING, "audio", NULL);
		}

		if (!udpsrc || !fakesink) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "Failed to create tx-monitor elements, cannot listen for primary sender\n");
			goto bksnd_error;
		} else {
			g_object_set(udpsrc, "address", data->tx_ip_addr, "port", data->tx_port,
						 // #ifdef _WIN32
						 //  Disable IP_MULTICAST_LOOP to avoid listening packets from same host
						 //  For Windows this needs to be set on the receiver's side
						 "loop", FALSE,
						 // #endif
						 "multicast-iface", data->rtp_iface, "caps", caps, NULL);

			g_object_set(fakesink, "async", FALSE, NULL);

			gst_bin_add_many(GST_BIN(pipeline), udpsrc, fakesink, NULL);
			// Count backup sender elements that were allocated via AL_ wrappers:
			// udpsrc, fakesink = 2 elements
			g_atomic_int_add(&stream->pipeline_elements_count, 2);
			bksnd_added_to_bin = TRUE; // bin now owns these - bksnd_error must not unref them

			if (!gst_element_link_many(udpsrc, fakesink, NULL)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "Failed to link tx-monitor elements, cannot listen for primary sender\n");
				goto bksnd_error;
			} else {
				stream->pause_backup_sender = FALSE;
				stream->backup_sender_idle_wait_ms = data->backup_sender_idle_wait_ms;

				/* add a timer to check for remote sender's buffers every `backup_sender_idle_wait_ms` to resumek
				  our Tx as soon as possible once the remote Tx stops */
				stream->backup_timer_src =
					attach_stream_timeout(stream, data->backup_sender_idle_wait_ms, backup_sender_timeout_cb);
			}
		}
		DA_gst_caps_unref(caps);
		caps = NULL;

		GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PAUSED); // added extra check
		if (ret == GST_STATE_CHANGE_FAILURE) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Pipeline state change failed\n");
			goto bksnd_error;
		}

// normal exit
		DA_gst_caps_unref(caps);
		caps = NULL;
		DA_NoNulling_dec_objs(udpsrc);
		DA_NoNulling_dec_objs(fakesink);
		// accounted for now: cleared so the exit: label does not decrement them a second time
		udpsrc = NULL;
		fakesink = NULL;

		goto bksnd_continue;

	bksnd_error:
		DA_gst_caps_unref(caps);
		caps = NULL;
		if (bksnd_added_to_bin) {
			// gst_bin_add_many() already ran (link failure or the PAUSED state
			// change failing afterwards): the bin owns these now - accounting
			// only, same reasoning as ddirRX_error/ddirTX_error above.
			if (udpsrc) DA_NoNulling_dec_objs(udpsrc);
			if (fakesink) DA_NoNulling_dec_objs(fakesink);
		} else {
			// Failed before gst_bin_add_many() ran (creation failure): no owner
			// yet, so a real unref is needed here or they leak.
			DA_gst_object_unref(GST_OBJECT(udpsrc));
			DA_gst_object_unref(GST_OBJECT(fakesink));
		}
		udpsrc = NULL;
		fakesink = NULL;
		goto error;
	}

	// ---
bksnd_continue: 
	bus = AL_gst_pipeline_get_bus(GST_PIPELINE(pipeline));
	// One watch per bus, attached to this stream's context (gst_bus_add_watch() would use the shared default one)
	stream->bus_watch_src = gst_bus_create_watch(bus);
	g_source_set_callback(stream->bus_watch_src, (GSourceFunc)bus_callback, stream, NULL);
	g_source_attach(stream->bus_watch_src, stream->context);
	DA_gst_object_unref(GST_OBJECT(bus));
	bus = NULL;

	stream->error_cb = error_cb;
	stream->pipeline = GST_PIPELINE(pipeline);
	stream->mainloop = g_main_loop_new(stream->context, FALSE);
	// The thread (which sets the pipeline PLAYING) is started at the end, once the clock is chosen and
	// pipeline_active is set: starting it here raced both (deinterleave_pad_added bails while inactive).
	stream->sample_rate = data->sample_rate;

	g_atomic_int_set(&stream->clock_sync, 0);

	gst_element_set_start_time(pipeline, GST_CLOCK_TIME_NONE);
	gst_element_set_base_time(pipeline, 0);

	if (rtp_pay) {
		/* We have data->codec_ms of latency in the audiointerleave, so add that in */
		/* FIXME: we should be cleverer and apply the pipeline latency as computed instead */
		// A negative total (large negative rtp-ts-offset) is clamped to 0: converting it to an unsigned value was
		// undefined. RTP timestamps wrap at 2^32 (G_MAXUINT32 + 1), not at G_MAXUINT32.
		double offset_ms = data->codec_ms + data->rtp_ts_offset;
		if (offset_ms < 0) offset_ms = 0;
		g_object_set(rtp_pay, "timestamp-offset",
					 (guint)(gst_util_uint64_scale_int((guint64)(offset_ms * GST_MSECOND), data->sample_rate, GST_SECOND) %
							 ((guint64)G_MAXUINT32 + 1)),
					 NULL);
	}

	if (rtpdepay && data->synthetic_ptp) {
		if (stream->clock) {
			DA_gst_object_unref(GST_OBJECT(stream->clock)); // check - added
			stream->clock = NULL;
		}
		stream->clock = AL_g_object_new_clock(GST_TYPE_SYSTEM_CLOCK, "name", "SyntheticPtpClock", NULL);

		stream->rx_stats_src = attach_stream_timeout(stream, SYNTHETIC_CLOCK_INTERVAL_MS, update_clock);
		/* We'll set the pipeline clock once it's synced */
	} else {
		if (stream->clock) {
			DA_gst_object_unref(GST_OBJECT(stream->clock)); /// added check
			stream->clock = NULL;
		}
		gst_pipeline_use_clock(GST_PIPELINE(pipeline), data->clock);
		stream->ptp_clock_in_use = data->clock; // a later PTP (re)sync on this same clock needs no restart
		g_atomic_int_set(&stream->clock_sync, 1);
	}

	// RX leftover now lives on each appsink (see rx_leftover_get), nothing to reset here
	goto exit;

error:
	if (pipeline) gst_element_set_state(pipeline, GST_STATE_NULL); // added check
	DA_gst_object_unref(GST_OBJECT(pipeline));
	pipeline = NULL;
	// If the TX element set was already handed to the bin (tx_added_to_bin), the
	// gst_object_unref(pipeline) above just tore rtp_pay down along with the rest
	// of the bin's children - unreffing it again here would be a use-after-free.
	// Only real-unref it when it was never given to a bin (RX-only pipelines where
	// rtp_pay stays NULL, or a TX failure that happened before gst_bin_add_many()
	// ran, in which case ddirTX_error already real-freed it and set it NULL, making
	// this a safe no-op).
	if (!tx_added_to_bin) {
		DA_gst_object_unref(GST_OBJECT(rtp_pay));
	} else if (rtp_pay) {
		DA_NoNulling_dec_objs(rtp_pay); // bin already freed it - accounting only
	}
	rtp_pay = NULL;

	if (stream != NULL) {
		if (stream->clock != NULL) {
			DA_gst_object_unref(GST_OBJECT(stream->clock)); // added - check
			stream->clock = NULL;
		} else {
			DA_NoNulling_dec_objs(GST_OBJECT(stream->clock)); // accounting
		}
		// The thread is only started on success, so no callback can be running. The backup sender timer may
		// already be attached (it is added before the PAUSED state change that can fail): it held a pointer to
		// the stream freed below.
		destroy_source(&stream->backup_timer_src);
		destroy_source(&stream->bus_watch_src);
		destroy_source(&stream->rx_stats_src);
		if (stream->mainloop) g_main_loop_unref(stream->mainloop);
		if (stream->context) g_main_context_unref(stream->context);
		g_mutex_clear(&stream->clock_lock);
		g_free(stream);			//not counted
		stream = NULL;
	}
	return NULL;

exit:
	// accounting
	DA_NoNulling_dec_objs(pipeline);
	DA_NoNulling_dec_objs(rtp_pay);
	DA_NoNulling_dec_objs(stream->clock);
	//DA_NoNulling_dec_chars(stream);  not counted
	DA_NoNulling_dec_objs(udpsrc);
	DA_NoNulling_dec_objs(fakesink);
	g_atomic_int_set(&stream->pipeline_active, 1); // Mark as active
	// Last: the thread sets the pipeline PLAYING and runs this stream's main loop
	stream->thread = g_thread_new(pipeline_name, start_pipeline, stream);
	return stream;
}


void use_ptp_clock(g_stream_t *stream, GstClock *ptp_clock)		//locked by caller
{
	if (!stream|| !g_atomic_int_get(&stream->pipeline_active)) {
		goto error;
	}

	// Already running on this PTP clock (a re-sync after a short loss of sync): restarting the pipeline would
	// only drop audio on every stream.
	if (stream->ptp_clock_in_use == ptp_clock) goto error;

	g_atomic_int_set(&stream->clock_sync, 0);
	gst_element_set_state(GST_ELEMENT(stream->pipeline), GST_STATE_READY);

	/* rx_stats_src is set only when Rx is operational and the pipeline clock is not ptp.
	   Under clock_lock: update_clock() may be running on the stream's own thread right now. */
	g_mutex_lock(&stream->clock_lock);
	destroy_source(&stream->rx_stats_src);
	if (stream->clock) { // not counted: already uncounted at create_pipeline exit
		gst_object_unref(GST_OBJECT(stream->clock));
		stream->clock = NULL;
	}
	g_mutex_unlock(&stream->clock_lock);

	gst_pipeline_use_clock(GST_PIPELINE(stream->pipeline), ptp_clock);
	gst_pipeline_set_clock(GST_PIPELINE(stream->pipeline), ptp_clock);
	gst_element_set_state(GST_ELEMENT(stream->pipeline), GST_STATE_PLAYING);
	dump_pipeline(stream->pipeline, "ptp-clock-switch");
	stream->ptp_clock_in_use = ptp_clock;
	g_atomic_int_set(&stream->clock_sync, 1);


error:
	return;
}

void *start_pipeline(void *data)
{
	g_stream_t *stream = (g_stream_t *)data;
	g_main_context_push_thread_default(stream->context);
	gst_element_set_state(GST_ELEMENT(stream->pipeline), GST_STATE_PLAYING);

	dump_pipeline(stream->pipeline, "start-pipeline");
	start_mainloop(stream->mainloop);
	g_main_context_pop_thread_default(stream->context);
	return NULL;
}



void flush_all_queues(g_stream_t *stream)
{
	if (!stream || !stream->pipeline) return;

	GstIterator *iter = gst_bin_iterate_elements(GST_BIN(stream->pipeline));
	GValue item = G_VALUE_INIT;

	while (gst_iterator_next(iter, &item) == GST_ITERATOR_OK) {
		GstElement *element = g_value_get_object(&item);
		GstElementFactory *factory = gst_element_get_factory(element);

		if (factory) {
			const gchar *factory_name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));

			// Flush Queues
			if (g_strcmp0(factory_name, "queue") == 0 || g_strcmp0(factory_name, "ts-queue") == 0) {
				GstPad *sinkpad = gst_element_get_static_pad(element, "sink");
				if (sinkpad) {
					gst_pad_send_event(sinkpad, gst_event_new_flush_start());
					gst_pad_send_event(sinkpad, gst_event_new_flush_stop(TRUE));
					gst_object_unref(sinkpad);
				}
			}
			// Flush AppSrc
			else if (g_strcmp0(factory_name, "appsrc") == 0) {
				GstPad *srcpad = gst_element_get_static_pad(element, "src");
				if (srcpad) {
					// Send flush downstream from appsrc
					gst_pad_send_event(srcpad, gst_event_new_flush_start());
					gst_pad_send_event(srcpad, gst_event_new_flush_stop(TRUE));
					gst_object_unref(srcpad);
				}
			}
		}
		g_value_reset(&item);
	}
	gst_iterator_free(iter);
}



// Here be demons/dragons - be careful what you change and maintain order of operations
// if this runs while calls are in progress, some deallocations do not occur
// this is why there is the atomic flag that indicates it is in progress
// and it must be checked in critical sections push pull bufs and pad ops
//
void stop_pipeline(g_stream_t *stream)
{
	if (!stream || !g_atomic_int_get(&stream->pipeline_active)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Pipeline already stopped, skipping\n");
		goto error;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Stopping pipeline...\n");

	// immediately stops audio I/O
	g_atomic_int_set(&stream->pipeline_active, 0);

	// Give active threads time to see flag and exit cleanly
	g_usleep(100000); // 100ms should be sufficient (pull timeout is 10ms)

	// STOP THE STREAM'S MAIN LOOP FIRST: its thread runs the bus watch and the timers (update_clock,
	// backup_sender_timeout_cb). Once it is joined none of them can be running, so the sources, the clock and
	// the stream can be freed safely (g_source_remove() never waited for a callback already in progress).
	if (stream->mainloop) {
		// g_main_loop_quit() alone is lost if the thread has not entered g_main_loop_run() yet (run resets the
		// flag), and the join below would then hang: also queue the quit on the loop's own context.
		GSource *quit_src = g_idle_source_new();
		g_source_set_callback(quit_src, quit_mainloop_cb, stream->mainloop, NULL);
		g_source_attach(quit_src, stream->context);
		g_source_unref(quit_src);
		g_main_loop_quit(stream->mainloop);
	}
	if (stream->thread != NULL) {
		g_thread_join(stream->thread);
		stream->thread = NULL;
	}

	destroy_source(&stream->backup_timer_src);
	destroy_source(&stream->rx_stats_src);
	if (stream->bus_watch_src) {
		// Drain all pending messages first
		GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(stream->pipeline));
		if (bus) {
			GstMessage *msg;
			while ((msg = gst_bus_pop(bus)) != NULL) {
				gst_message_unref(msg); // Free queued messages
			}
			gst_object_unref(bus);
		}
		destroy_source(&stream->bus_watch_src);
	}

	// DISCONNECT SIGNALS BEFORE NULL STATE (CRITICAL - elements still exist)
	if (stream->deinterleave_signal_id > 0) {
		GstElement *deinterleave = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), "rx-deinterleave");
		if (deinterleave) {
			g_signal_handler_block(deinterleave, stream->deinterleave_signal_id); // Block first
			g_signal_handler_disconnect(deinterleave, stream->deinterleave_signal_id);
			DA_gst_object_unref(GST_OBJECT(deinterleave));
			deinterleave = NULL;
		}
		stream->deinterleave_signal_id = 0;
	}

	if (stream->jitterbuf_signal_id > 0) {
		GstElement *rtpjitbuf = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), "rx-jitbuf");
		if (rtpjitbuf) {
			g_signal_handler_disconnect(rtpjitbuf, stream->jitterbuf_signal_id);
			DA_gst_object_unref(GST_OBJECT(rtpjitbuf));
			rtpjitbuf = NULL;
		}
		stream->jitterbuf_signal_id = 0;
	}


	// Diagnostic only. These elements were already taken off g_alloc_counts.objs when the bin took them over
	// (create_pipeline's exit paths, add_appsink): subtracting them again here drove 'objs' negative on every
	// stream stop / reload.
	int remaining = g_atomic_int_get(&stream->pipeline_elements_count);
	if (remaining > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
						  "%d elements will be destroyed with the pipeline\n", remaining);
	} else if (remaining < 0) {
		// This indicates a bug: more removes than adds
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "ERROR: pipeline_elements_count is negative (%d) - accounting mismatch!\n", remaining);
	}
	// DUMP PIPELINE (still live)
	dump_pipeline(stream->pipeline, "pipeline-stop");

	// Drain all appsinks BEFORE setting pipeline to NULL
	GstIterator *iter = gst_bin_iterate_elements(GST_BIN(stream->pipeline));
	GValue item = G_VALUE_INIT;
	int total_drained = 0;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "=== Pipeline Memory Diagnostic ===\n");
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Flushing all pipeline elements...\n");

	while (gst_iterator_next(iter, &item) == GST_ITERATOR_OK) {
		GstElement *element = g_value_get_object(&item);
		//const gchar *name = gst_element_get_name(element);
		

		// Force flush on ALL elements
		GstPad *sinkpad = gst_element_get_static_pad(element, "sink");
		if (sinkpad) {
			gst_pad_send_event(sinkpad, gst_event_new_flush_start());
			gst_pad_send_event(sinkpad, gst_event_new_flush_stop(TRUE));
			gst_object_unref(sinkpad);
		}

		GstElementFactory *factory = gst_element_get_factory(element);
		const gchar *factory_name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));

		// Check if this is a queue element
		if (g_strcmp0(factory_name, "queue") == 0 || g_strcmp0(factory_name, "ts-queue") == 0) {
			guint current_level_buffers = 0;
			guint current_level_bytes = 0;
			g_object_get(element, "current-level-buffers", &current_level_buffers, "current-level-bytes",
						 &current_level_bytes, NULL);

			if (current_level_buffers > 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Queue '%s': %u buffers, %u bytes\n",
								  GST_ELEMENT_NAME(element),
								  current_level_buffers, current_level_bytes);
			}
		}

		if (GST_IS_APP_SINK(element)) {
			// Check if samples are queued
			GstSample *sample;
			int drained = 0;

			// Force EOS first
			gst_app_sink_set_emit_signals(GST_APP_SINK(element), FALSE);

			// Drain what is queued (no wait: a 50 ms timeout per appsink only slowed every stop/reload down)
			while ((sample = gst_app_sink_try_pull_sample(GST_APP_SINK(element), 0))) {
				AL_cnt_samples(sample); // accounting: freed with DA_ below
				DA_gst_sample_unref(sample);
				drained++;
				if (drained > 1000) 
					break; // Safety limit
			}
			total_drained += drained;
		}
		g_value_reset(&item);
	}

	gst_iterator_free(iter);

	if (total_drained > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Drained %d orphaned samples during shutdown\n",
						  total_drained);
	}


	// NULL STATE - destroys ALL elements safely
	//switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Setting pipeline to NULL...\n");
	gst_element_set_state(GST_ELEMENT(stream->pipeline), GST_STATE_NULL);

	GstState state, pending;
	GstStateChangeReturn ret = gst_element_get_state(
		(GstElement *)GST_OBJECT(stream->pipeline), &state, &pending, 5 * GST_SECOND); /* or GST_CLOCK_TIME_NONE */

	if (ret != GST_STATE_CHANGE_SUCCESS || state != GST_STATE_NULL) { 
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to stop pipeline ..\n");
	}

	// UNREF PIPELINE (frees everything) - not counted: already uncounted at create_pipeline exit
	gst_object_unref(GST_OBJECT(stream->pipeline));
	stream->pipeline = NULL;

	// CLEANUP CLOCK - not counted: already uncounted at create_pipeline exit
	if (stream->clock) {
		gst_object_unref(GST_OBJECT(stream->clock));
		stream->clock = NULL;
	}

	// MAINLOOP + CONTEXT (the thread was joined at the top)
	if (stream->mainloop) {
		g_main_loop_unref(stream->mainloop);
		stream->mainloop = NULL;
	}
	if (stream->context) {
		g_main_context_unref(stream->context);
		stream->context = NULL;
	}
	g_mutex_clear(&stream->clock_lock);

	// MUTEX CLEANUP 
	for (int i = 0; i < MAX_IO_CHANNELS; i++) {
		gint timeout_count = 0;
		const gint MAX_TIMEOUT = 100; // 1 second (100 * 10ms)
		gboolean got_lock = FALSE;

		// Keep trying to acquire the lock
		while (!got_lock && timeout_count < MAX_TIMEOUT) {
			got_lock = g_rec_mutex_trylock(&stream->appsrc_mutexes[i]);
			if (!got_lock) {
				g_usleep(10000); // 10ms
				timeout_count++;
			}
		}

		if (!got_lock) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "Mutex %d still locked after 1s timeout - NOT clearing (leak to avoid crash)\n", i);
			// DO NOT call g_rec_mutex_clear() - leak it instead of crashing
			continue;
		}

		// Successfully acquired lock - safe to clear
		g_rec_mutex_unlock(&stream->appsrc_mutexes[i]);
		g_rec_mutex_clear(&stream->appsrc_mutexes[i]);
	}


	int elem_count_final = g_atomic_int_get(&stream->pipeline_elements_count);
	int objs_final = g_alloc_counts.objs;

	//  FINAL FREE
	g_free(stream);
	stream = NULL;

	periodic_mem_check(FALSE); // de allocate memory here if required
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Pipeline cleaned. Final elem_count=%d, objs=%d\n",
					  elem_count_final, objs_final);
	return;
error:
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Pipeline stop error, no stream found\n");
	return;
}



void teardown_mainloop(GMainLoop *mainloop)
{
	if (!mainloop) return;
	g_main_loop_quit(mainloop);
	g_main_loop_unref(mainloop);
}


void start_mainloop(GMainLoop *mainloop)
{
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Running mainloop\n");
	g_main_loop_run(mainloop);

}


gboolean push_buffer(g_stream_t *stream, unsigned char *payload, guint len, guint ch_idx, switch_timer_t *timer)
{
	gboolean retval = FALSE;
	GstElement *appsrc = NULL;
	GstBuffer *buf = NULL;
	// Fast atomic check
	if (!stream || ch_idx >= MAX_IO_CHANNELS 
		|| !g_atomic_int_get(&stream->pipeline_active)) {
		goto error; // Pipeline stopping, bail immediately
	}

	// per channel lock
	GRecMutex *ch_mutex = &stream->appsrc_mutexes[ch_idx];
	g_rec_mutex_lock(ch_mutex);

	GstPipeline *pipeline = stream->pipeline;
	if (!pipeline || !g_atomic_int_get(&stream->pipeline_active)) { // added check
		goto exit;
	}

	GstState cur_state = GST_STATE_NULL;
	GstState pending_state = GST_STATE_NULL;

	GstMapInfo info;
	GstFlowReturn result;
	gchar name[ELEMENT_NAME_SIZE];


	NAME_ELEMENT(name, "appsrc", ch_idx);
	appsrc = AL_gst_bin_get_by_name(GST_BIN(pipeline), name);	//check 

  	g_rec_mutex_unlock(ch_mutex);
	switch_core_timer_next(timer);						//wait a bit
	g_rec_mutex_lock(ch_mutex);

	if (!appsrc ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Failed to find appsrc in the pipeline\n");
		goto exit;
	}

			
	if (!g_atomic_int_get(&stream->clock_sync)) {
		retval = TRUE;
		goto exit;
	}

	gst_element_get_state(GST_ELEMENT(pipeline), &cur_state, &pending_state, 0);
	if (cur_state != GST_STATE_PAUSED && cur_state != GST_STATE_PLAYING) {
		retval = TRUE;
		goto exit;
	}


	buf = AL_gst_buffer_new_allocate(NULL, len, NULL);			
	if (!buf ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to allocate buffer\n");
		goto exit; 
	}

	if (!gst_buffer_map(buf, &info, GST_MAP_WRITE)) {		//MU here kills audio from phone to BP
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to get buffer map\n");
		goto exit; 
	}

	memcpy(info.data, payload, len);
	gst_buffer_unmap(buf, &info);	

	g_signal_emit_by_name(appsrc, "push-buffer", buf, &result);
	// switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Pushed buffer\n");


	if (result == GST_FLOW_ERROR) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to do 'push-buffer' \n");
		goto exit;
	}
	// fall thru, no error

	retval = TRUE;

exit:
	DA_gst_buffer_unref(buf);
	DA_gst_object_unref(GST_OBJECT(appsrc));
	g_rec_mutex_unlock(ch_mutex);
	return retval;

error:
	return 0;
}

// Per-appsink partial-buffer carry-over for pull_buffers(). Attached to the appsink as GObject
// data so it is created lazily and freed automatically when the appsink is destroyed
// (remove_appsink / pipeline teardown) - no stale bytes survive into a new session.
typedef struct {
	gsize len;
	unsigned char data[SWITCH_RECOMMENDED_BUFFER_SIZE];
} rx_leftover_t;

#define RX_LEFTOVER_KEY "aes67-rx-leftover"

static rx_leftover_t *rx_leftover_get(GstElement *appsink)
{
	rx_leftover_t *lo = (rx_leftover_t *)g_object_get_data(G_OBJECT(appsink), RX_LEFTOVER_KEY);
	if (!lo) {
		lo = g_new0(rx_leftover_t, 1);
		g_object_set_data_full(G_OBJECT(appsink), RX_LEFTOVER_KEY, lo, g_free);
	}
	return lo;
}

//
// critical to manage threads properly here
//
int pull_buffers(g_stream_t *stream, unsigned char *payload, 
				guint needed_bytes, guint ch_idx, switch_timer_t *timer,
				 gchar *session)
{
	GstBuffer *buf = NULL;
	GstSample *sample = NULL;
	GstElement *appsink = NULL;
	rx_leftover_t *lo = NULL;

	gsize total_bytes = 0;
	if (!stream || ch_idx >= MAX_IO_CHANNELS 
		|| !g_atomic_int_get(&stream->pipeline_active))
		goto error; 

	GstState cur_state = GST_STATE_NULL, pending_state=GST_STATE_NULL;

	GstMapInfo info;
	gchar name[ELEMENT_NAME_SIZE];

	// PER-CHANNEL lock (critical)
	GRecMutex *ch_mutex = &stream->appsrc_mutexes[ch_idx];
	g_rec_mutex_lock(ch_mutex);

	if (session == NULL)
		NAME_ELEMENT(name, "appsink", ch_idx);
	else
		NAME_SESSION_ELEMENT(name, "appsink", ch_idx, session);

	// Double-check after acquiring channel mutex
	if (!g_atomic_int_get(&stream->pipeline_active)) { 
		goto exit;
	}

	appsink = gst_bin_get_by_name(GST_BIN(stream->pipeline), name); // threadsafe
	if (!appsink) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to find %s in the pipeline\n", name);
		goto exit;
	}
	gst_element_get_state(GST_ELEMENT(stream->pipeline), 
		&cur_state, &pending_state, 0); 

	if (cur_state != GST_STATE_PAUSED && cur_state != GST_STATE_PLAYING) {
		goto exit;
	}

	if (gst_app_sink_is_eos(GST_APP_SINK(appsink))) { 
		goto exit;
	}

	// Note: assumes leftover_bytes will never be more than buflen, which is
	// likely true (packet is limited to MTU, while buflen is 8192); guarded below - an oversize
	// remainder is truncated and logged

	// Leftover is kept on the appsink itself (one appsink per session per channel), NOT per
	// stream channel: several sessions can listen on the same RX channel through their own
	// tee->queue->appsink branch, and a shared per-channel leftover spliced one session's tail
	// bytes into another session's frame (a hard discontinuity = click).
	lo = rx_leftover_get(appsink);
	if (lo && lo->len) {
		gsize copy = lo->len <= needed_bytes ? lo->len : needed_bytes;
		memcpy(payload, lo->data, copy);
		total_bytes += copy;
		lo->len -= copy;
		// Shift any unconsumed remainder to the front; previously the next call re-read the
		// already-consumed bytes from offset 0 (replayed stale audio).
		if (lo->len) memmove(lo->data, lo->data + copy, lo->len);
	}


	while (total_bytes < needed_bytes) {
		// switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "pulling buffer\n");
		if (!g_atomic_int_get(&stream->pipeline_active)) {
			goto exit;
		}
	
		g_rec_mutex_unlock(ch_mutex);
		sample = gst_app_sink_try_pull_sample(GST_APP_SINK(appsink),
			10 * GST_MSECOND);	
		g_rec_mutex_lock(ch_mutex);
	
		if (!sample) {
			// switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Failed to pull sample\n");
			g_rec_mutex_unlock(ch_mutex);
			switch_cond_next();
			g_rec_mutex_lock(ch_mutex);
			break;
		}

		AL_cnt_samples(sample); // count the successful allocation BEFORE any DA_ unref below

		if (!g_atomic_int_get(&stream->pipeline_active)) {
			DA_gst_sample_unref(sample); 
			sample = NULL;
			break;
		}

		buf = gst_sample_get_buffer(sample);	 // no alloc no count
												
		if (!g_atomic_int_get(&stream->pipeline_active)) {
			DA_gst_sample_unref(sample);
			sample = NULL;
			goto exit;
		}

		if (!buf) {
			DA_gst_sample_unref(sample);
			sample = NULL;
			continue;
		}

		if (!g_atomic_int_get(&stream->pipeline_active)) {
			DA_gst_sample_unref(sample);
			sample = NULL;
			goto exit;
		}

		gboolean r = gst_buffer_map(buf, &info, GST_MAP_READ);

		if (r) {
			gsize take = info.size;
			if (total_bytes + take > needed_bytes) {
				gsize want = needed_bytes - total_bytes;
				gsize extra = take - want;
				if (lo) {
					if (extra > sizeof(lo->data)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
										  "pull_buffers: %s leftover %u bytes exceeds %u, truncated\n", name,
										  (unsigned)extra, (unsigned)sizeof(lo->data));
						extra = sizeof(lo->data);
					}
					memcpy(lo->data, info.data + want, extra);
					lo->len = extra;
				}
				take = want;
			}
			memcpy(payload + total_bytes, info.data, take);
			total_bytes += take;
			gst_buffer_unmap(buf, &info); // only unmap a successful map
		}
		DA_gst_sample_unref(sample);
		sample = NULL;
	}

#if 0
  {
    // Dump data to file
    char name[100];
    int fd;

    NAME_ELEMENT (name, "/tmp/raw", ch_idx);
    fd = open (name, O_WRONLY | O_CREAT | O_APPEND);

    write (fd, payload, total_bytes);
    close (fd);
  }
#endif

	// switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "%u Returning needed %d, total_bytes: %d\n", ch_idx,
	// needed_bytes, total_bytes); switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Leftover %lu\n",
	// stream->leftover_bytes[ch_idx]);

// fall thru

exit:
	if (appsink) {
		gst_object_unref(appsink); 
	}
	DA_gst_sample_unref(sample);
	g_rec_mutex_unlock(ch_mutex);
error:
	return (int) total_bytes;
}




//caller must free returned string!!
gchar *get_rtp_stats(g_stream_t *stream)
{
	GstElement *rtpjitbuf = NULL;
	gchar *stats_str = NULL;		//fixed: dynamic allocation required since this is NOT on the stack

	if (!stream || !g_atomic_int_get(&stream->pipeline_active)) { 
		goto done_no_unlock; 
	}


	rtpjitbuf = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), "rx-jitbuf");

	if (rtpjitbuf) {
		GstStructure *stats = NULL;
		g_object_get(G_OBJECT(rtpjitbuf), "stats", &stats, NULL);
		if (stats) AL_cnt_structs(stats); // accounting: freed with DA_gst_structure_free
		gchar *jb_str = gst_structure_to_string(stats);
		stats_str = g_strdup_printf("%s rx-click-repair=%s, clicks-repaired=%" G_GUINT64_FORMAT,
									jb_str ? jb_str : "", get_rx_click_repair() ? "on" : "off",
									(guint64)stream->rx_clicks_repaired);
		g_free(jb_str);
		DA_gst_structure_free(stats); // added

		stats = NULL;
		DA_gst_object_unref(GST_OBJECT(rtpjitbuf));
	} else {
		stats_str = g_strdup_printf(""); // must be heap
	}

done_no_unlock:
	return stats_str;			//deallocated by caller!!
}



void drop_output_buffers(gboolean drop, g_stream_t *stream)
{
	if (!stream || !g_atomic_int_get(&stream->pipeline_active)) { 
		goto done_no_unlock; 
	}
	GstElement *tx_valve = NULL;
	gchar name[ELEMENT_NAME_SIZE];


	tx_valve = AL_gst_bin_get_by_name(GST_BIN(stream->pipeline), "tx-valve"); 
	if (!tx_valve) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to get valve element in the pipeline\n");
		goto exit;
	}

	g_object_set(tx_valve, "drop", drop, NULL);

	g_snprintf(name, ELEMENT_NAME_SIZE, "tx-drop-%d", drop);
	dump_pipeline(stream->pipeline, name);
	//fall thru
exit:
	DA_gst_object_unref(GST_OBJECT(tx_valve));
done_no_unlock:
	return;
}
