/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2013, Anthony Minessale II <anthm@freeswitch.org>
 *
 * mod_vosk - Speech recognition using Vosk server (Windows x64 port)
 Threaded version - 2026-11-05 - eliminates clicks - but uses a bigger buffer  not deployed
 2026-12-09: 127-tap polyphase decimating FIR (vosk_fir.h, replaces the 13-tap filter that aliased >8 kHz noise),
             WebSocket sends serialised by a send mutex with a bounded partial-send loop (the socket is non-blocking),
             optional per-call audio retention (asr_json_param_vosk_save_audio=<path.wav>), version logged at load.
 2026-12-09b: endpoint-ignore-words - filler-only partials ("the" from the lgraph model on line noise) no longer
              trigger the forced final that cut the listen short ~2.6 s after "Ready".
 2026-12-13: a pause inside a command no longer cuts it short. The Vosk server ends a phrase after ~1 s of silence
             and its final skipped endpoint-incomplete-ms, so "conference thirty <pause> six" joined conference 30.
             A server final that cannot end a command (vosk_phrase_incomplete) is now held for up to
             endpoint-incomplete-ms and the next part is appended (text and word confidences).
 2026-12-13b/c: (1) a server final made only of endpoint-ignore-words ("the" from line noise during silence) ends the
             listen as silence (empty result: "Please repeat") instead of as words ("I didn't get that"). [unk] is
             not a filler: unintelligible speech is unchanged ("I didn't get that").
             (2) a phrase that is already a whole level or leave command ("reset headset", "turn up mic", "lower
             volume", "no conference", "leave conference") is complete although its last word is in
             endpoint-incomplete-words, so it is no longer held endpoint-incomplete-ms. The shapes mirror
             Communicator's AsrCommandParser (Up/Down/Reset [mic] headset/volume..., Leave conference...); checked
             with Communicator's parser (tools\asr-parser-tests): no further word turns them into another command.
 2026-12-28: the built-in lead words and alias words always count, also when vosk.conf.xml has an older list. A site file from
             before 1.20 has no "airlock", so "airlock two" was cut to "airlock" after endpoint-silence-ms (700).
 2026-12-15: a decided result (incl. the empty no-input / filler-only "silence") is no longer overwritten by the next
             server message before get_results collects it (the listen ran on to the 60 s hang-up).
 2026-12-14: fillers (endpoint-ignore-words, now also please / okay / thanks / can you / i want to ...) are skipped when
             judging whether a phrase is finished ("conference thirty um ... six" waits for the six); the "to" of
             "i want to" / "like to" / "take me to" is part of the filler. A filler-only final no longer ends the listen
             when no-input-timeout-ms is on: the command may still follow.
 2026-12-14: "two" ends a phrase where it is a whole number: "to"/"too" (heard for two) count as "two" unless they follow
             go / switch / connect ("go to" may go on), and a units word straight after an alias word
             (endpoint-alias-words, default "airlock lock") is complete. "airlock two" and "conference forty to" were
             held endpoint-incomplete-ms (1.8 s) before the reply.
             no-input-timeout-ms: when nothing but silence / endpoint-ignore-words has been heard that long after the
             listen started, the listen ends as silence (empty result, "Please repeat"). After the 10 s listen window
             the Vosk server took ~5.5 s more to send its final, so each silent listen cost ~15.5 s and two silent
             listens used the 45 s MaxRequestMs budget (suite case X11). [unk] counts as speech. 0 = off.
 */

static char *version_date = "2026-12-28";

#define __PRETTY_FUNCTION__ __func__
#include <switch.h>
#include "vosk_fir.h"
#ifndef _MSC_VER
#include <netinet/tcp.h>
#endif

#ifdef _MSC_VER
// #pragma comment(lib, "C:/Development/GitHub/GERRAudio/SIPServer/x64/Release/FreeSwitchCore.lib")
#endif

#define WS_OP_CONTINUATION 0x00
#define WS_OP_TEXT 0x01
#define WS_OP_BINARY 0x02
#define WS_OP_CLOSE 0x08
#define WS_OP_PING 0x09
#define WS_OP_PONG 0x0A

#define WS_MAX_PAYLOAD (1024 * 1024)
#define WS_IO_TIMEOUT_US 250000

#define VOSK_IS_EAGAIN(s) ((s) == 11 || (s) == 35 || (s) == 120007 || (s) == 730035)

SWITCH_MODULE_LOAD_FUNCTION(mod_vosk_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_vosk_shutdown);
SWITCH_MODULE_DEFINITION(mod_vosk, mod_vosk_load, mod_vosk_shutdown, NULL);

static switch_mutex_t *MUTEX = NULL;
static switch_event_node_t *NODE = NULL;

// configs
static struct {
	char *server_url;
	char *server_ip;
	switch_port_t server_port;
	int return_json;
	int auto_reload;
	int endpoint_silence_ms;
	/* Longer forced-final timeout while the phrase is clearly unfinished (see vosk_phrase_incomplete) */
	int endpoint_incomplete_ms;
	char *endpoint_incomplete_words; /* " w1 w2 ... " (padded with spaces, lower case) */
	/* Partials made only of these words do not count as speech for the forced-final endpoint: the large lgraph model
	 * returns "the" on line noise / silence, which ended the listen ~2.6 s after "Ready" (found 9 Dec) */
	char *endpoint_ignore_words; /* " w1 w2 ... " (padded with spaces, lower case) */
	/* 2026-12-14: alias words ("airlock 1".."airlock 100"): a units word right after one is a whole alias number */
	char *endpoint_alias_words; /* " w1 w2 ... " (padded with spaces, lower case) */
	/* 2026-12-14: end a listen in which no speech was heard this long after it started (0 = off) */
	int no_input_timeout_ms;
	int speech_complete_timeout;
	char *recognition_words;
	float min_confidence;
	int vad_mode;
	int debug_pcm;

	switch_memory_pool_t *pool;
} globals;

typedef struct {
	switch_socket_t *ws;
	char *result;
	switch_mutex_t *mutex;
	int sample_rate;
	int handshake_done;
	int16_t *out_buffer;
	switch_size_t out_max_len;
	char *last_partial;
	switch_time_t last_partial_time;

	/* A server final that cannot end a command ("conference thirty", "airlock", "join"), held while the rest may
	 * follow: {"text": ..., "result": [word confidences]} of every part so far, and when the last part arrived */
	cJSON *held;
	switch_time_t held_time;
	/* vosk->result is a final decided on (accepted, released or forced): check_results is called twice per result
	 * (media bug, then speech thread) and must not treat it as a new server final the second time */
	int result_ready;

	/* 2026-12-14 no-input timeout: when the current listen started, and whether any speech (a word that is not an
	 * endpoint-ignore-word; [unk] counts) has been heard in it */
	switch_time_t listen_start;
	int speech_seen;

	/* 48 -> 16 kHz decimating filter state (history + phase carried across frames, see vosk_fir.h) */
	vosk_fir_state_t fir;

	/* Serialises every WebSocket send (audio, config, pong, close): the read thread answers pings while the media
	 * thread sends audio, and a frame must never be interleaved with another */
	switch_mutex_t *send_mutex;

	/* Optional audio retention (asr_json_param_vosk_save_audio): 16 kHz audio exactly as sent to Vosk, kept in
	 * memory (at most VOSK_SAVE_MAX_SAMPLES) and written by a pool thread after close */
	char *save_path;
	int16_t *save_buf;
	switch_size_t save_len;
	unsigned long long save_dropped;

	/* Despike (5-point Hampel-style) state: last 4 RAW input samples, plus counters */
	int16_t desp_hist[4];
	unsigned long long desp_replaced;
	unsigned long long desp_total;

	char *rx_buf;
	switch_size_t rx_cap;
	char *frag_buf;
	switch_size_t frag_len;
	switch_size_t frag_cap;
	int frag_active;

	switch_thread_t *read_thread;
	volatile int running;

	/* Extra grammar words supplied per session through the asr_json_param_vosk_extra_words
	 * variable ('|' separated), and whether the config JSON has been sent to the server yet */
	char *extra_words;
	int config_sent;
} vosk_t;

/* -------------------------------------------------------------------------
 * WebSocket frame helpers
 * ---------------------------------------------------------------------- */

/* Sends all len bytes. The socket is non-blocking after the handshake (timeout 0), so a send can be partial or return
 * EAGAIN: loop until everything is out, giving up after WS_IO_TIMEOUT_US (a stalled Vosk server must not hold the
 * media thread). A frame that is cut short leaves the stream unusable, so any failure ends the recognition. */
static switch_status_t ws_send_all(switch_socket_t *sock, const char *buf, switch_size_t len)
{
	switch_time_t deadline = switch_micro_time_now() + WS_IO_TIMEOUT_US;

	while (len > 0) {
		switch_size_t n = len;
		switch_status_t st = switch_socket_send(sock, buf, &n);

		if (n > 0 && n <= len) {
			buf += n;
			len -= n;
			if (len == 0) break;
		}
		if (st == SWITCH_STATUS_SUCCESS && n > 0) continue;
		if (st != SWITCH_STATUS_SUCCESS && !VOSK_IS_EAGAIN(st)) return SWITCH_STATUS_GENERR;
		if (switch_micro_time_now() > deadline) return SWITCH_STATUS_TIMEOUT;
		switch_sleep(1000);
	}
	return SWITCH_STATUS_SUCCESS;
}

/* Builds one complete masked client frame (header + payload) and sends it under send_mutex, so frames from the media
 * thread (audio, config, close) and the read thread (pong) are never interleaved. */
static switch_status_t ws_send_frame(switch_socket_t *sock, switch_mutex_t *send_mutex, unsigned char opcode,
									 const char *payload, switch_size_t plen)
{
	char stack_frame[2048 + 8];
	char *frame = stack_frame;
	unsigned char mask[4];
	switch_size_t hlen, i;
	switch_status_t st;

	if (!sock || (plen > 0 && !payload) || plen > 65535) return SWITCH_STATUS_FALSE;
	if (plen + 8 > sizeof(stack_frame)) {
		frame = (char *)malloc(plen + 8);
		if (!frame) return SWITCH_STATUS_MEMERR;
	}

	mask[0] = (unsigned char)(rand() & 0xFF);
	mask[1] = (unsigned char)(rand() & 0xFF);
	mask[2] = (unsigned char)(rand() & 0xFF);
	mask[3] = (unsigned char)(rand() & 0xFF);

	((unsigned char *)frame)[0] = (unsigned char)(0x80 | opcode);
	if (plen <= 125) {
		((unsigned char *)frame)[1] = (unsigned char)(0x80 | plen);
		hlen = 2;
	} else {
		((unsigned char *)frame)[1] = (unsigned char)(0x80 | 126); /* 16-bit extended length, masked */
		((unsigned char *)frame)[2] = (unsigned char)((plen >> 8) & 0xFF);
		((unsigned char *)frame)[3] = (unsigned char)(plen & 0xFF);
		hlen = 4;
	}
	memcpy(frame + hlen, mask, 4);
	hlen += 4;
	for (i = 0; i < plen; i++) frame[hlen + i] = (char)(payload[i] ^ mask[i % 4]);

	if (send_mutex) switch_mutex_lock(send_mutex);
	st = ws_send_all(sock, frame, hlen + plen);
	if (send_mutex) switch_mutex_unlock(send_mutex);

	if (frame != stack_frame) free(frame);
	return st;
}

static switch_status_t ws_send_binary(switch_socket_t *sock, switch_mutex_t *send_mutex, const char *payload,
									  switch_size_t payload_len)
{
	if (!payload || payload_len == 0) return SWITCH_STATUS_FALSE;
	return ws_send_frame(sock, send_mutex, WS_OP_BINARY, payload, payload_len);
}

static switch_status_t ws_send_text(switch_socket_t *sock, switch_mutex_t *send_mutex, const char *text)
{
	return ws_send_frame(sock, send_mutex, WS_OP_TEXT, text, strlen(text));
}

static switch_status_t ws_send_pong(switch_socket_t *sock, switch_mutex_t *send_mutex, const char *payload,
									switch_size_t plen)
{
	if (plen > 125) return SWITCH_STATUS_FALSE;
	return ws_send_frame(sock, send_mutex, WS_OP_PONG, payload, plen);
}

/* -------------------------------------------------------------------------
 * Audio retention: WAV writer (runs on a FreeSWITCH pool thread, never on the media thread)
 * ---------------------------------------------------------------------- */
#define VOSK_SAVE_MAX_SAMPLES (16000 * 15) /* 15 s at 16 kHz = 480 KB per call */

typedef struct {
	char *path;
	int16_t *buf;
	switch_size_t n;
} vosk_wav_job_t;

static volatile int vosk_wav_warned = 0;

static void vosk_put_le(unsigned char *p, uint32_t v, int bytes)
{
	int i;
	for (i = 0; i < bytes; i++) p[i] = (unsigned char)((v >> (8 * i)) & 0xFF);
}

static void *SWITCH_THREAD_FUNC vosk_wav_writer(switch_thread_t *thread, void *obj)
{
	vosk_wav_job_t *job = (vosk_wav_job_t *)obj;
	char *tmp = switch_mprintf("%s.part", job->path);
	unsigned char h[44];
	uint32_t data_bytes = (uint32_t)(job->n * sizeof(int16_t));
	FILE *f = tmp ? fopen(tmp, "wb") : NULL;
	int ok = 0;

	if (f) {
		memcpy(h, "RIFF", 4);
		vosk_put_le(h + 4, 36 + data_bytes, 4);
		memcpy(h + 8, "WAVEfmt ", 8);
		vosk_put_le(h + 16, 16, 4);			/* fmt chunk size */
		vosk_put_le(h + 20, 1, 2);			/* PCM */
		vosk_put_le(h + 22, 1, 2);			/* mono */
		vosk_put_le(h + 24, 16000, 4);		/* sample rate */
		vosk_put_le(h + 28, 16000 * 2, 4);	/* byte rate */
		vosk_put_le(h + 32, 2, 2);			/* block align */
		vosk_put_le(h + 34, 16, 2);			/* bits per sample */
		memcpy(h + 36, "data", 4);
		vosk_put_le(h + 40, data_bytes, 4);
		ok = fwrite(h, 1, sizeof(h), f) == sizeof(h) && fwrite(job->buf, 1, data_bytes, f) == data_bytes;
		ok = (fclose(f) == 0) && ok;
		/* written under a .part name and renamed, so a reader never sees a half-written file */
		if (ok) {
			remove(job->path);
			ok = rename(tmp, job->path) == 0;
		}
		if (!ok) remove(tmp);
	}
	if (!ok && !vosk_wav_warned) {
		vosk_wav_warned = 1; /* logged once per process; later failures are silent */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_vosk: could not write saved audio %s (folder missing or no permission?) - further "
						  "failures are not logged\n",
						  job->path);
	}
	switch_safe_free(tmp);
	free(job->buf);
	free(job->path);
	free(job);
	return NULL;
}

/* A save path from the channel variable: an absolute-looking .wav path, no "..", sane length */
static int vosk_save_path_ok(const char *p)
{
	size_t l;
	if (zstr(p)) return 0;
	l = strlen(p);
	if (l < 8 || l > 1000) return 0;
	if (strcasecmp(p + l - 4, ".wav")) return 0;
	if (strstr(p, "..")) return 0;
	return 1;
}

static switch_status_t ws_recv_exact(switch_socket_t *sock, char *buf, switch_size_t want)
{
	switch_size_t got = 0;
	switch_time_t deadline = switch_micro_time_now() + WS_IO_TIMEOUT_US;

	while (got < want) {
		switch_size_t n = want - got;
		switch_status_t st = switch_socket_recv(sock, buf + got, &n);

		if (st == SWITCH_STATUS_SUCCESS) {
			if (n == 0) return SWITCH_STATUS_GENERR;
			got += n;
			continue;
		}
		if (VOSK_IS_EAGAIN(st)) {
			if (switch_micro_time_now() > deadline) return SWITCH_STATUS_TIMEOUT;
			switch_sleep(1000);
			continue;
		}
		return SWITCH_STATUS_GENERR;
	}
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t vosk_buf_reserve(char **buf, switch_size_t *cap, switch_size_t need)
{
	char *p;
	switch_size_t ncap;

	if (need <= *cap) return SWITCH_STATUS_SUCCESS;

	ncap = *cap ? *cap : 1024;
	while (ncap < need) ncap *= 2;

	p = (char *)realloc(*buf, ncap);
	if (!p) return SWITCH_STATUS_MEMERR;

	*buf = p;
	*cap = ncap;
	return SWITCH_STATUS_SUCCESS;
}

/* 1 when r is a final result with non-empty text (from the server, or forced by vosk_check_results_locked) */
static int vosk_is_nonempty_final(const char *r)
{
	cJSON *root;
	const char *t;
	int ok;

	if (!r || strstr(r, "\"partial\"")) return 0;
	root = cJSON_Parse(r);
	t = (root && cJSON_HasObjectItem(root, "text")) ? cJSON_GetObjectCstr(root, "text") : NULL;
	ok = (t && *t);
	if (root) cJSON_Delete(root);
	return ok;
}

static void vosk_handle_text(vosk_t *vosk, const char *text)
{
	int is_partial = strstr(text, "\"partial\"") != NULL;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: rx text frame: %s\n", text);

	/* A final result not yet collected by get_results must not be replaced by the next partial: the server
	 * answers every 20 ms audio frame, so a final followed quickly by a partial (e.g. after a slow decode)
	 * was lost and the command never reached the dialplan. */
	if (is_partial && vosk_is_nonempty_final(vosk->result)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: keeping unread final, partial ignored\n");
		return;
	}
	/* 2026-12-15: a result already decided (result_ready: accepted, released, forced, filler-only or no-input silence) is
	   kept until get_results collects it, also when it is empty. The empty "silence" result of no-input-timeout-ms was
	   replaced by the next partial and the listen went on until the dialplan's 60 s hang-up (live suite run 5, X07). */
	if (vosk->result_ready && vosk->result) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: keeping decided result, new %s ignored\n",
						  is_partial ? "partial" : "final");
		return;
	}

	switch_safe_free(vosk->result);
	vosk->result = switch_safe_strdup(text);
	vosk->result_ready = 0;
	if (is_partial) {
		if (!vosk->last_partial || strcmp(vosk->last_partial, text) != 0) {
			switch_safe_free(vosk->last_partial);
			vosk->last_partial = switch_safe_strdup(text);
			vosk->last_partial_time = switch_micro_time_now();
		}
	}
}

/* -------------------------------------------------------------------------
 * Background Read Thread
 * ---------------------------------------------------------------------- */
static void *SWITCH_THREAD_FUNC vosk_read_thread(switch_thread_t *thread, void *obj)
{
	vosk_t *vosk = (vosk_t *)obj;
	switch_pollfd_t pollfd = {0};
	int32_t num_fds = 0;
	unsigned char hdr[2];
	unsigned char fin, opcode, masked_flag;
	unsigned char mask_key[4] = {0, 0, 0, 0};
	uint64_t payload_len;
	switch_size_t n;

	pollfd.desc_type = SWITCH_POLL_SOCKET;
	pollfd.desc.s = vosk->ws;
	pollfd.reqevents = SWITCH_POLLIN | SWITCH_POLLERR;
	pollfd.client_data = vosk;

	while (vosk->running && vosk->ws) {
		/* Poll with a 50ms timeout. If nothing arrives, loop and check running flag again. */
		if (switch_poll(&pollfd, 1, &num_fds, 50000) != SWITCH_STATUS_SUCCESS || num_fds <= 0) { continue; }
		if (!(pollfd.rtnevents & SWITCH_POLLIN)) { continue; }

		if (ws_recv_exact(vosk->ws, (char *)hdr, 2) != SWITCH_STATUS_SUCCESS) break;

		fin = (hdr[0] >> 7) & 0x01;
		opcode = hdr[0] & 0x0F;
		masked_flag = (hdr[1] >> 7) & 0x01;
		payload_len = hdr[1] & 0x7F;

		if (payload_len == 126) {
			unsigned char ext[2];
			if (ws_recv_exact(vosk->ws, (char *)ext, 2) != SWITCH_STATUS_SUCCESS) break;
			payload_len = ((uint64_t)ext[0] << 8) | ext[1];
		} else if (payload_len == 127) {
			unsigned char ext[8];
			if (ws_recv_exact(vosk->ws, (char *)ext, 8) != SWITCH_STATUS_SUCCESS) break;
			payload_len = 0;
			for (int b = 0; b < 8; b++) payload_len = (payload_len << 8) | ext[b];
		}

		if (payload_len > WS_MAX_PAYLOAD || (opcode >= 0x08 && payload_len > 125)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "mod_vosk: implausible WS frame, ending recognition\n");
			break;
		}

		if (masked_flag && ws_recv_exact(vosk->ws, (char *)mask_key, 4) != SWITCH_STATUS_SUCCESS) break;

		n = (switch_size_t)payload_len;
		if (vosk_buf_reserve(&vosk->rx_buf, &vosk->rx_cap, n + 1) != SWITCH_STATUS_SUCCESS) break;

		if (n > 0) {
			if (ws_recv_exact(vosk->ws, vosk->rx_buf, n) != SWITCH_STATUS_SUCCESS) break;
			if (masked_flag) {
				for (switch_size_t i = 0; i < n; i++) vosk->rx_buf[i] ^= mask_key[i % 4];
			}
		}
		vosk->rx_buf[n] = '\0';

		switch (opcode) {
		case WS_OP_TEXT:
		case WS_OP_CONTINUATION:
			if (opcode == WS_OP_TEXT) {
				vosk->frag_len = 0;
				vosk->frag_active = 0;
				if (fin) {
					if (n > 0) {
						/* Lock mutex ONLY when updating shared strings */
						switch_mutex_lock(vosk->mutex);
						vosk_handle_text(vosk, vosk->rx_buf);
						switch_mutex_unlock(vosk->mutex);
					}
					break;
				}
				vosk->frag_active = 1;
			} else if (!vosk->frag_active) {
				break;
			}

			if (vosk->frag_len + n > WS_MAX_PAYLOAD ||
				vosk_buf_reserve(&vosk->frag_buf, &vosk->frag_cap, vosk->frag_len + n + 1) != SWITCH_STATUS_SUCCESS) {
				vosk->frag_len = 0;
				vosk->frag_active = 0;
				break;
			}
			memcpy(vosk->frag_buf + vosk->frag_len, vosk->rx_buf, n);
			vosk->frag_len += n;

			if (fin) {
				vosk->frag_buf[vosk->frag_len] = '\0';
				if (vosk->frag_len > 0) {
					switch_mutex_lock(vosk->mutex);
					vosk_handle_text(vosk, vosk->frag_buf);
					switch_mutex_unlock(vosk->mutex);
				}
				vosk->frag_len = 0;
				vosk->frag_active = 0;
			}
			break;

		case WS_OP_PING:
			/* Sending PONG is fast enough to do without locking, ws_send_pong is self-contained */
			ws_send_pong(vosk->ws, vosk->send_mutex, vosk->rx_buf, n);
			break;

		case WS_OP_CLOSE:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_vosk: server sent WS CLOSE\n");
			vosk->running = 0;
			break;

		default:
			break;
		}
	}

	/* However the loop ended (server CLOSE, read error, timeout, bad frame): tell vosk_asr_feed, which
	 * otherwise kept sending audio to a connection nobody reads any more */
	if (vosk->running) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_vosk: connection to the Vosk server lost\n");
	}
	vosk->running = 0;
	return NULL;
}

/* -------------------------------------------------------------------------
 * vosk_asr_open
 * ---------------------------------------------------------------------- */
static switch_status_t vosk_asr_open(switch_asr_handle_t *ah, const char *codec, int rate, const char *dest,
									 switch_asr_flag_t *flags)
{
	vosk_t *vosk = NULL;
	switch_socket_t *socket = NULL;
	switch_sockaddr_t *sa = NULL;
	switch_threadattr_t *thd_attr = NULL;

	if (!(vosk = (vosk_t *)switch_core_alloc(ah->memory_pool, sizeof(*vosk)))) { return SWITCH_STATUS_MEMERR; }
	ah->private_info = vosk;

	switch_mutex_init(&vosk->mutex, SWITCH_MUTEX_NESTED, ah->memory_pool);
	switch_mutex_init(&vosk->send_mutex, SWITCH_MUTEX_NESTED, ah->memory_pool);
	vosk->handshake_done = 0;
	vosk->result = NULL;
	vosk->read_thread = NULL;
	vosk->running = 0;

	vosk->last_partial = NULL;
	vosk->last_partial_time = 0;
	vosk->held = NULL;
	vosk->held_time = 0;
	vosk->result_ready = 0;
	vosk->listen_start = switch_micro_time_now();
	vosk->speech_seen = 0;

	vosk->rx_buf = NULL;
	vosk->rx_cap = 0;
	vosk->frag_buf = NULL;
	vosk->frag_len = 0;
	vosk->frag_cap = 0;
	vosk->frag_active = 0;
	vosk_fir_reset(&vosk->fir);

	vosk->extra_words = NULL;
	vosk->config_sent = 0;

	vosk->save_path = NULL;
	vosk->save_buf = NULL;
	vosk->save_len = 0;
	vosk->save_dropped = 0;

	memset(vosk->desp_hist, 0, sizeof(vosk->desp_hist));
	vosk->desp_replaced = 0;
	vosk->desp_total = 0;

	ah->rate = 48000;
	vosk->sample_rate = 48000;
	ah->codec = switch_core_strdup(ah->memory_pool, "L16");
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					  "mod_vosk: opened at %dHz (will downsample to 16kHz via FIR)\n", ah->rate);

	if (switch_sockaddr_info_get(&sa, globals.server_ip, SWITCH_UNSPEC, globals.server_port, 0, ah->memory_pool) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: sockaddr_info_get failed for %s:%d\n",
						  globals.server_ip, globals.server_port);
		return SWITCH_STATUS_GENERR;
	}

	if (switch_socket_create(&socket, switch_sockaddr_get_family(sa), SOCK_STREAM, SWITCH_PROTO_TCP, ah->memory_pool) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: socket_create failed\n");
		return SWITCH_STATUS_GENERR;
	}

	switch_socket_timeout_set(socket, 5000000);
	if (switch_socket_connect(socket, sa) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: connect to %s:%d failed\n",
						  globals.server_ip, globals.server_port);
		switch_socket_close(socket);
		return SWITCH_STATUS_GENERR;
	}

	if (switch_socket_opt_set(socket, SWITCH_SO_TCP_NODELAY, 1) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_vosk: Could not set TCP_NODELAY\n");
	}

	{
		const char *hs = "GET / HTTP/1.1\r\n"
						 "Host: 127.0.0.1:2700\r\n"
						 "Upgrade: websocket\r\n"
						 "Connection: Upgrade\r\n"
						 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
						 "Sec-WebSocket-Version: 13\r\n"
						 "\r\n";
		switch_size_t hs_len = strlen(hs);

		if (switch_socket_send(socket, hs, &hs_len) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: failed to send WS upgrade request\n");
			switch_socket_close(socket);
			return SWITCH_STATUS_GENERR;
		}

		switch_socket_timeout_set(socket, 2000000);
		char resp[4096] = {0};
		int total = 0;
		while (total < (int)sizeof(resp) - 1) {
			switch_size_t chunk = sizeof(resp) - total - 1;
			switch_status_t rs = switch_socket_recv(socket, resp + total, &chunk);
			if (rs != SWITCH_STATUS_SUCCESS || chunk == 0) break;
			total += (int)chunk;
			resp[total] = '\0';
			if (strstr(resp, "\r\n\r\n")) break;
		}
		switch_socket_timeout_set(socket, 0);

		if (!strstr(resp, "101")) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "mod_vosk: WS upgrade failed (no 101). Response:\n%s\n", resp);
			switch_socket_close(socket);
			return SWITCH_STATUS_GENERR;
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: WS upgrade OK\n");
	}

	/* The config JSON is no longer sent here: FreeSWITCH delivers asr_json_param_* variables
	 * after open, so it is sent from vosk_asr_load_grammar (or the first feed) instead */

	vosk->out_max_len = 16000 * sizeof(int16_t);
	vosk->out_buffer = (int16_t *)switch_core_alloc(ah->memory_pool, vosk->out_max_len);

	vosk->ws = socket;
	vosk->handshake_done = 1;

	/* IGNITE THE BACKGROUND READ THREAD */
	vosk->running = 1;
	switch_threadattr_create(&thd_attr, ah->memory_pool);
	switch_threadattr_detach_set(thd_attr, 0);
	switch_thread_create(&vosk->read_thread, thd_attr, vosk_read_thread, vosk, ah->memory_pool);

	return SWITCH_STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Grammar / config JSON
 * ---------------------------------------------------------------------- */

/* Appends each '|' separated entry of extra (trimmed, lowercased, quoted) to the grammar in buf,
 * skipping empty entries, entries containing quotes or backslashes, and entries already present. */
static void vosk_append_extra_words(char *buf, switch_size_t cap, const char *extra)
{
	const char *p = extra;

	while (p && *p) {
		const char *end = strchr(p, '|');
		switch_size_t len = end ? (switch_size_t)(end - p) : strlen(p);
		char word[256];
		char quoted[260];
		switch_size_t i, w = 0;
		int bad = 0;

		while (len > 0 && (*p == ' ' || *p == '\t')) {
			p++;
			len--;
		}
		while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;

		if (len > 0 && len < sizeof(word)) {
			for (i = 0; i < len; i++) {
				char c = p[i];
				if (c == '"' || c == '\\' || (unsigned char)c < 0x20) {
					bad = 1;
					break;
				}
				word[w++] = (char)tolower((unsigned char)c);
			}
			word[w] = '\0';

			if (!bad && w > 0) {
				switch_snprintf(quoted, sizeof(quoted), "\"%s\"", word);
				if (!strstr(buf, quoted) && strlen(buf) + strlen(quoted) + 3 < cap) {
					if (buf[0]) strcat(buf, ", ");
					strcat(buf, quoted);
				}
			}
		}

		p = end ? end + 1 : NULL;
	}
}

/* Sends the config JSON once per session: the vosk.conf grammar plus any extra words */
static switch_status_t vosk_send_config(vosk_t *vosk)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	char *words = NULL;
	char *cfg_json = NULL;
	switch_size_t cap;

	switch_mutex_lock(vosk->mutex);

	if (vosk->config_sent) goto done;

	if (!vosk->ws || !vosk->handshake_done) {
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	switch_mutex_lock(MUTEX);
	cap = (globals.recognition_words ? strlen(globals.recognition_words) : 0) +
		  (vosk->extra_words ? strlen(vosk->extra_words) * 2 + 64 : 0) + 64;
	words = (char *)malloc(cap);
	if (words) {
		switch_snprintf(words, cap, "%s", globals.recognition_words ? globals.recognition_words : "");
		/* strip trailing whitespace from the CDATA block so appended entries follow cleanly */
		{
			switch_size_t wl = strlen(words);
			while (wl > 0 &&
				   (words[wl - 1] == ' ' || words[wl - 1] == '\n' || words[wl - 1] == '\r' || words[wl - 1] == '\t')) {
				words[--wl] = '\0';
			}
		}
		if (vosk->extra_words) vosk_append_extra_words(words, cap, vosk->extra_words);

		cfg_json = switch_mprintf("{\"config\":{\"sample_rate\":16000,\"min_confidence\":%f,\"vad_mode\":%d,"
								  "\"speech_complete_timeout\":%d,\"grammar\":[%s]}}",
								  globals.min_confidence, globals.vad_mode, globals.speech_complete_timeout, words);
	}
	switch_mutex_unlock(MUTEX);

	if (!cfg_json) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: failed to allocate config JSON memory\n");
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	// Log the final JSON string to verify CDATA parsed correctly
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: final JSON config payload:\n%s\n", cfg_json);

	if (ws_send_text(vosk->ws, vosk->send_mutex, cfg_json) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk: failed to send config JSON\n");
		status = SWITCH_STATUS_GENERR;
		goto done;
	}

	vosk->config_sent = 1;

done:
	switch_safe_free(cfg_json);
	switch_safe_free(words);
	switch_mutex_unlock(vosk->mutex);
	return status;
}

/* -------------------------------------------------------------------------
 * vosk_asr_close
 * ---------------------------------------------------------------------- */
static switch_status_t vosk_asr_close(switch_asr_handle_t *ah, switch_asr_flag_t *flags)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;

	if (vosk->desp_total > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "mod_vosk: despike replaced %llu of %llu input samples (%.4f%%)\n", vosk->desp_replaced,
						  vosk->desp_total, 100.0 * (double)vosk->desp_replaced / (double)vosk->desp_total);
	}

	/* SIGNAL BACKGROUND THREAD TO STOP AND WAIT FOR IT */
	vosk->running = 0;
	if (vosk->read_thread) {
		switch_status_t st;
		switch_thread_join(&st, vosk->read_thread);
		vosk->read_thread = NULL;
	}

	switch_mutex_lock(vosk->mutex);
	if (vosk->ws) {
		if (vosk->handshake_done) { ws_send_frame(vosk->ws, vosk->send_mutex, WS_OP_CLOSE, NULL, 0); }
		switch_socket_close(vosk->ws);
		vosk->ws = NULL;
	}

	/* Saved audio: hand the buffer to a pool thread that writes the WAV, so disk speed never stalls this thread */
	if (vosk->save_buf) {
		vosk_wav_job_t *job = NULL;
		switch_thread_data_t *td = NULL;

		if (vosk->save_path && vosk->save_len > 0 && (job = (vosk_wav_job_t *)calloc(1, sizeof(*job))) &&
			(job->path = strdup(vosk->save_path)) && (td = (switch_thread_data_t *)calloc(1, sizeof(*td)))) {
			job->buf = vosk->save_buf;
			job->n = vosk->save_len;
			vosk->save_buf = NULL;
			td->func = vosk_wav_writer;
			td->obj = job;
			td->alloc = 1; /* the pool frees td */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "mod_vosk: saving %u ms of audio to %s%s\n",
							  (unsigned)(job->n / 16), job->path, vosk->save_dropped ? " (truncated at 15 s)" : "");
			if (switch_thread_pool_launch_thread(&td) != SWITCH_STATUS_SUCCESS) {
				vosk->save_buf = job->buf; /* not launched: freed below */
				free(job->path);
				free(job);
				switch_safe_free(td);
			}
		} else {
			if (job) {
				switch_safe_free(job->path);
				free(job);
			}
		}
		switch_safe_free(vosk->save_buf);
		vosk->save_len = 0;
	}

	switch_set_flag(ah, SWITCH_ASR_FLAG_CLOSED);
	switch_safe_free(vosk->result);

	switch_safe_free(vosk->last_partial);
	if (vosk->held) {
		cJSON_Delete(vosk->held);
		vosk->held = NULL;
	}

	switch_safe_free(vosk->rx_buf);
	vosk->rx_cap = 0;
	switch_safe_free(vosk->frag_buf);
	vosk->frag_cap = 0;
	vosk->frag_len = 0;
	vosk->frag_active = 0;

	switch_mutex_unlock(vosk->mutex);
	return SWITCH_STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * Despike helpers
 * ---------------------------------------------------------------------- */
#ifndef DESPIKE_THRESH
#define DESPIKE_THRESH 6000
#endif

static int16_t median5_s16(int16_t a, int16_t b, int16_t c, int16_t d, int16_t e)
{
	int16_t v[5];
	int i, j;

	v[0] = a;
	v[1] = b;
	v[2] = c;
	v[3] = d;
	v[4] = e;
	for (i = 1; i < 5; i++) {
		int16_t key = v[i];
		for (j = i - 1; j >= 0 && v[j] > key; j--) { v[j + 1] = v[j]; }
		v[j + 1] = key;
	}
	return v[2];
}

/* -------------------------------------------------------------------------
 * vosk_asr_feed (NOW STRICTLY NON-BLOCKING)
 * ---------------------------------------------------------------------- */
static switch_status_t vosk_asr_feed(switch_asr_handle_t *ah, void *data, unsigned int len, switch_asr_flag_t *flags)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;

	if (switch_test_flag(ah, SWITCH_ASR_FLAG_CLOSED)) return SWITCH_STATUS_BREAK;
	if (!vosk->handshake_done) return SWITCH_STATUS_BREAK;
	if (!vosk->running) return SWITCH_STATUS_BREAK; /* Thread failed or closed */

	/* Normally sent by load_grammar; this covers audio arriving before it */
	if (!vosk->config_sent && vosk_send_config(vosk) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_BREAK;

	switch_mutex_lock(vosk->mutex);

	if (!vosk->ws) {
		switch_mutex_unlock(vosk->mutex);
		return SWITCH_STATUS_BREAK;
	}

	/* ---- Audio → Vosk -------------------------------------------------- */
	if (len > 0) {
		if (len % sizeof(int16_t) != 0) {
			switch_mutex_unlock(vosk->mutex);
			return SWITCH_STATUS_SUCCESS;
		}

		int in_sample_count = (int)(len / sizeof(int16_t));
		int16_t *in_samples = (int16_t *)data;
		if (globals.debug_pcm) {
			char fname_in[256];
			sprintf(fname_in, "C:/inetpub/SIPServer/sounds/debug_in_%p.pcm", (void *)ah);
			FILE *f_in = fopen(fname_in, "ab");
			if (f_in) {
				fwrite(data, 1, len, f_in);
				fclose(f_in);
			}
		}

		/* Robust despike: conditional 5-point median, in place, state carried across frames. */
		{
			int16_t h0 = vosk->desp_hist[0], h1 = vosk->desp_hist[1];
			int16_t h2 = vosk->desp_hist[2], h3 = vosk->desp_hist[3];

			for (int i = 0; i < in_sample_count; i++) {
				int16_t x = in_samples[i];
				int16_t c = h2;
				int16_t m = median5_s16(h0, h1, h2, h3, x);
				int d = (int)c - (int)m;

				if (d > DESPIKE_THRESH || d < -DESPIKE_THRESH) {
					c = m;
					vosk->desp_replaced++;
				}
				in_samples[i] = c;
				h0 = h1;
				h1 = h2;
				h2 = h3;
				h3 = x;
			}

			vosk->desp_hist[0] = h0;
			vosk->desp_hist[1] = h1;
			vosk->desp_hist[2] = h2;
			vosk->desp_hist[3] = h3;
			vosk->desp_total += (unsigned long long)in_sample_count;
		}

		/* 48 -> 16 kHz: 127-tap linear-phase low-pass, only the kept samples computed (vosk_fir.h) */
		int16_t *out_samples = vosk->out_buffer;
		int out_cap = (int)(vosk->out_max_len / sizeof(int16_t));

		if (in_sample_count / VOSK_FIR_DECIM + 1 > out_cap) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "mod_vosk: frame of %u bytes exceeds output buffer, dropped\n", len);
			switch_mutex_unlock(vosk->mutex);
			return SWITCH_STATUS_SUCCESS;
		}

		int out_sample_count = vosk_fir_process(&vosk->fir, in_samples, in_sample_count, out_samples, out_cap);
		switch_size_t out_bytes = (switch_size_t)(out_sample_count * sizeof(int16_t));

		if (out_sample_count == 0) {
			switch_mutex_unlock(vosk->mutex);
			return SWITCH_STATUS_SUCCESS;
		}

		/* Audio retention: keep exactly what is sent to Vosk, bounded; never fails the call */
		if (vosk->save_path) {
			if (!vosk->save_buf) vosk->save_buf = (int16_t *)malloc(VOSK_SAVE_MAX_SAMPLES * sizeof(int16_t));
			if (vosk->save_buf) {
				switch_size_t room = VOSK_SAVE_MAX_SAMPLES - vosk->save_len;
				switch_size_t take = (switch_size_t)out_sample_count < room ? (switch_size_t)out_sample_count : room;
				memcpy(vosk->save_buf + vosk->save_len, out_samples, take * sizeof(int16_t));
				vosk->save_len += take;
				vosk->save_dropped += (unsigned long long)(out_sample_count - take);
			}
		}

		if (globals.debug_pcm) {
			char fname_out[256];
			sprintf(fname_out, "C:/inetpub/SIPServer/sounds/debug_out_%p.pcm", (void *)ah);
			FILE *f_out = fopen(fname_out, "ab");
			if (f_out) {
				fwrite(out_samples, 1, out_bytes, f_out);
				fclose(f_out);
			}
		}

		switch_status_t sr = ws_send_binary(vosk->ws, vosk->send_mutex, (const char *)out_samples, out_bytes);

		if (sr != SWITCH_STATUS_SUCCESS) {
			switch_mutex_unlock(vosk->mutex);
			return SWITCH_STATUS_BREAK;
		}
	}

	switch_mutex_unlock(vosk->mutex);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t vosk_asr_pause(switch_asr_handle_t *ah) { return SWITCH_STATUS_SUCCESS; }
static switch_status_t vosk_asr_resume(switch_asr_handle_t *ah) { return SWITCH_STATUS_SUCCESS; }
static switch_status_t vosk_asr_start_input_timers(switch_asr_handle_t *ah) { return SWITCH_STATUS_SUCCESS; }

static switch_status_t vosk_asr_load_grammar(switch_asr_handle_t *ah, const char *grammar, const char *name)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;

	/* FreeSWITCH applies asr_json_param_* variables just before this call, so the extra words are known now */
	if (!vosk) return SWITCH_STATUS_FALSE;
	return vosk_send_config(vosk);
}

/* Receives asr_json_param_<name> channel or global variables, applied by FreeSWITCH after open */
static void vosk_asr_text_param(switch_asr_handle_t *ah, char *param, const char *val)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;

	if (!vosk || zstr(param)) return;

	if (!strcasecmp(param, "vosk_extra_words")) {
		switch_mutex_lock(vosk->mutex);
		vosk->extra_words = zstr(val) ? NULL : switch_core_strdup(ah->memory_pool, val);
		switch_mutex_unlock(vosk->mutex);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "mod_vosk: extra grammar words: %s\n",
						  vosk->extra_words ? vosk->extra_words : "(none)");
	} else if (!strcasecmp(param, "vosk_save_audio")) {
		/* Set per call by Communicator (SaveAudio in AsrOptions.xml): the WAV path for this request's audio */
		switch_mutex_lock(vosk->mutex);
		if (vosk_save_path_ok(val)) {
			vosk->save_path = switch_core_strdup(ah->memory_pool, val);
		} else {
			vosk->save_path = NULL;
			if (!zstr(val)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "mod_vosk: vosk_save_audio path rejected (must be a .wav path without ..): %s\n", val);
			}
		}
		switch_mutex_unlock(vosk->mutex);
	}
}
static switch_status_t vosk_asr_unload_grammar(switch_asr_handle_t *ah, const char *name)
{
	return SWITCH_STATUS_SUCCESS;
}

/* -------------------------------------------------------------------------
 * vosk_asr_check_results
 * ---------------------------------------------------------------------- */

/* -------------------------------------------------------------------------
 * Context-aware endpoint: a partial that obviously continues gets more time
 * ---------------------------------------------------------------------- */
static const char *VOSK_TENS[] = {"twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety", NULL};
static const char *VOSK_UNITS[] = {"one", "two", "three", "four", "five", "six", "seven", "eight", "nine", NULL};

static int vosk_word_in(const char *w, const char *const *list)
{
	for (; *list; list++)
		if (!strcasecmp(w, *list)) return 1;
	return 0;
}

/* 2026-12-14: the words of a phrase that carry meaning: [unk], endpoint-ignore-words (fillers such as "the", "please",
   "okay", "can you") and the "to" of a filler phrase ("i want to", "like to", "take me to") are left out. At most max
   words of up to 63 characters; returns how many. */
static int vosk_real_words(const char *phrase, char out[][64], int max)
{
	char buf[512], key[72], prev[64] = "", *tok, *save = NULL;
	int n = 0, filler;

	if (zstr(phrase)) return 0;
	switch_copy_string(buf, phrase, sizeof(buf));
	switch_mutex_lock(MUTEX);
	for (tok = strtok_s(buf, " \t", &save); tok; tok = strtok_s(NULL, " \t", &save)) {
		filler = !strcmp(tok, "[unk]");
		if (!filler && strlen(tok) <= sizeof(key) - 3 && globals.endpoint_ignore_words) {
			switch_snprintf(key, sizeof(key), " %s ", tok);
			filler = strstr(globals.endpoint_ignore_words, key) != NULL;
		}
		if (!filler && (!strcasecmp(tok, "to") || !strcasecmp(tok, "too")) &&
			(!strcasecmp(prev, "want") || !strcasecmp(prev, "like") || !strcasecmp(prev, "me")))
			filler = 1;
		switch_copy_string(prev, tok, sizeof(prev));
		if (filler) continue;
		if (n < max) switch_copy_string(out[n], tok, 64);
		n++;
	}
	switch_mutex_unlock(MUTEX);
	return n;
}

/* 1 when every word of the phrase is a filler (or [unk]): nothing real has been said yet */
static int vosk_phrase_only_fillers(const char *phrase)
{
	char w[1][64];
	return vosk_real_words(phrase, w, 1) == 0; /* empty, [unk] only, or fillers only */
}

/* 1 when the final is only endpoint-ignore-words (at least one, no [unk]): line noise, not speech.
   [unk] is excluded on purpose: unintelligible speech must still end the listen. */
static int vosk_final_only_fillers(const char *phrase)
{
	char buf[512], *tok, *save = NULL;
	int words = 0;

	if (zstr(phrase)) return 0;
	switch_copy_string(buf, phrase, sizeof(buf));
	for (tok = strtok_s(buf, " \t", &save); tok; tok = strtok_s(NULL, " \t", &save)) {
		if (!strcmp(tok, "[unk]")) return 0;
		words++;
	}
	return words > 0 && vosk_phrase_only_fillers(phrase);
}

/* Whole level / leave commands, mirroring Communicator's AsrCommandWords defaults and AsrCommandParser shapes:
 *   level: VERB [MIC] (HEADSET|VOLUME)*   at least one word after the verb ("reset headset", "turn up mic volume")
 *   leave: LEAVE (CONFERENCE)+            ("leave conference", "exit conferences"; "no" only as "no conference(s)")
 * Fillers and [unk] are skipped, as the parser drops them. */
static const char *VOSK_LEVEL_VERBS[] = {"up", "raise", "louder", "increase", "boost", "higher", "more", "down", "quieter",
										 "softer", "decrease", "lower", "less", "reset", "default", NULL};
static const char *VOSK_LEVEL_VERB_PREFIX[] = {"turn", "go", NULL}; /* "turn up", "go down" ... */
static const char *VOSK_UPDOWN[] = {"up", "down", NULL};
static const char *VOSK_MIC_WORDS[] = {"mic", "mike", "microphone", NULL};
static const char *VOSK_HV_WORDS[] = {"headset", "headsets", "headphone", "headphones", "earpiece", "volume", NULL};
static const char *VOSK_LEAVE_WORDS[] = {"leave", "exit", "disconnect", "remove", "clear", "cancel", NULL};
static const char *VOSK_CONF_WORDS[] = {"conference", "conferences", "channel", NULL};

static int vosk_phrase_whole_command(const char *phrase)
{
	char words[32][64];
	char *w[32];
	int n, i = 0, j;

	n = vosk_real_words(phrase, words, 32);
	if (n > 32) return 0;
	for (j = 0; j < n; j++) w[j] = words[j];
	if (n < 2) return 0;

	/* level */
	if (vosk_word_in(w[0], VOSK_LEVEL_VERB_PREFIX) && vosk_word_in(w[1], VOSK_UPDOWN)) i = 2;
	else if (vosk_word_in(w[0], VOSK_LEVEL_VERBS)) i = 1;
	if (i) {
		if (i >= n) return 0;
		if (vosk_word_in(w[i], VOSK_MIC_WORDS)) i++;
		for (j = i; j < n; j++)
			if (!vosk_word_in(w[j], VOSK_HV_WORDS)) return 0;
		return 1;
	}

	/* leave */
	if (!strcasecmp(w[0], "no")) {
		if (strcasecmp(w[1], "conference") && strcasecmp(w[1], "conferences")) return 0;
		i = 2;
	} else if (vosk_word_in(w[0], VOSK_LEAVE_WORDS)) {
		i = (!strcasecmp(w[1], "all") && (!strcasecmp(w[0], "leave") || !strcasecmp(w[0], "disconnect"))) ? 2 : 1;
		if (i >= n) return 0;
	} else {
		return 0;
	}
	for (j = i; j < n; j++)
		if (!vosk_word_in(w[j], VOSK_CONF_WORDS)) return 0;
	return 1;
}

static int vosk_word_in_config(const char *w)
{
	char key[64];
	int found;

	if (!*w || strlen(w) > sizeof(key) - 3) return 0;
	switch_snprintf(key, sizeof(key), " %s ", w);
	/* reloadxml (do_load) frees and replaces the string under MUTEX */
	switch_mutex_lock(MUTEX);
	found = globals.endpoint_incomplete_words && strstr(globals.endpoint_incomplete_words, key) != NULL;
	switch_mutex_unlock(MUTEX);
	return found;
}

static int vosk_word_is_alias(const char *w)
{
	char key[64];
	int found;

	if (!*w || strlen(w) > sizeof(key) - 3) return 0;
	switch_snprintf(key, sizeof(key), " %s ", w);
	switch_mutex_lock(MUTEX);
	found = globals.endpoint_alias_words && strstr(globals.endpoint_alias_words, key) != NULL;
	switch_mutex_unlock(MUTEX);
	return found;
}

/* 1 when the phrase cannot be finished yet, so a short pause must not end it:
 *   - it ends with a tens word ("conference thirty" -> "six" may follow; conferences are 26-99),
 *   - it ends with a units word straight after a lead word ("conference two" -> "seven" may follow;
 *     single-digit conferences do not exist),
 *   - it ends with a lead/command word ("conference", "join", "set volume" ...: endpoint-incomplete-words). */
static int vosk_phrase_incomplete(const char *phrase)
{
	char words[32][64];
	char last[64] = "", prev[64] = "";
	int n;

	if (zstr(phrase)) return 0;
	/* 2026-12-14: fillers are skipped ("conference thirty um" is still waiting for the units word) */
	n = vosk_real_words(phrase, words, 32);
	if (n > 32) n = 32;
	if (n >= 1) switch_copy_string(last, words[n - 1], sizeof(last));
	if (n >= 2) switch_copy_string(prev, words[n - 2], sizeof(prev));
	if (!*last) return 0;

	/* a whole level / leave command is finished, whatever its last word (2026-12-13b) */
	if (vosk_phrase_whole_command(phrase)) return 0;

	/* 2026-12-14: "to" / "too" are "two" (Communicator's parser reads them so) unless they follow go / switch / connect,
	   where "go to" may still go on */
	if ((!strcasecmp(last, "to") || !strcasecmp(last, "too")) && *prev && strcasecmp(prev, "go") && strcasecmp(prev, "switch") &&
		strcasecmp(prev, "connect"))
		switch_copy_string(last, "two", sizeof(last));
	/* 2026-12-14: a units word right after an alias word is a whole alias number ("airlock two") */
	if (vosk_word_in(last, VOSK_UNITS) && *prev && vosk_word_is_alias(prev)) return 0;

	if (vosk_word_in(last, VOSK_TENS)) return 1;
	/* ("thirty six" is complete: the tens words are in endpoint-incomplete-words only for their own sake) */
	if (vosk_word_in(last, VOSK_UNITS) && *prev && !vosk_word_in(prev, VOSK_TENS) && vosk_word_in_config(prev)) return 1;
	if (vosk_word_in_config(last)) return 1;
	return 0;
}

/* -------------------------------------------------------------------------
 * Held unfinished phrase (2026-12-13)
 * The Vosk server ends a phrase after ~1 s of silence. When that final cannot end a command ("conference thirty",
 * "join", "airlock", "pre", "mic"), the listen goes on: the final is held and the next part is appended to it.
 * ---------------------------------------------------------------------- */
static const char *vosk_held_text(vosk_t *vosk)
{
	return vosk->held ? cJSON_GetObjectCstr(vosk->held, "text") : NULL;
}

/* "a b" (either part may be empty); free() the result */
static char *vosk_join_phrase(const char *a, const char *b)
{
	if (zstr(a)) return strdup(zstr(b) ? "" : b);
	if (zstr(b)) return strdup(a);
	return switch_mprintf("%s %s", a, b);
}

/* {"text":"<phrase>"} without word confidences, as every forced final; free() the result */
static char *vosk_text_json(const char *phrase)
{
	cJSON *o = cJSON_CreateObject();
	char *out;

	cJSON_AddItemToObject(o, "text", cJSON_CreateString(phrase ? phrase : ""));
	out = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	return out;
}

/* The held phrase becomes the result: the listen ends with it */
static switch_status_t vosk_release_held_locked(vosk_t *vosk, const char *why)
{
	char *out = cJSON_PrintUnformatted(vosk->held);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "mod_vosk: held phrase released (%s): '%s'\n", why,
					  vosk_held_text(vosk) ? vosk_held_text(vosk) : "");
	cJSON_Delete(vosk->held);
	vosk->held = NULL;
	vosk->held_time = 0;
	if (!out) return SWITCH_STATUS_FALSE;
	switch_safe_free(vosk->result);
	vosk->result = out;
	vosk->result_ready = 1;
	return SWITCH_STATUS_SUCCESS;
}

/* Nothing (or only fillers) heard since the held part: keep waiting until endpoint-incomplete-ms has passed */
static switch_status_t vosk_held_wait_locked(vosk_t *vosk)
{
	if (vosk->held && (switch_micro_time_now() - vosk->held_time) > (switch_time_t)globals.endpoint_incomplete_ms * 1000)
		return vosk_release_held_locked(vosk, "no more speech");
	return SWITCH_STATUS_FALSE;
}

/* A final from the Vosk server. SUCCESS: the listen ends with vosk->result. FALSE: keep listening. */
static switch_status_t vosk_server_final_locked(vosk_t *vosk)
{
	cJSON *root = cJSON_Parse(vosk->result);
	const char *text = root ? cJSON_GetObjectCstr(root, "text") : NULL;
	int has_text = text && *text;

	/* 2026-12-13b: only fillers ("the" from line noise) is not speech: the listen ends as silence, with an empty
	   result, exactly as when the server returns an empty final (Communicator: "Please repeat"). It must end the
	   listen: the server may send nothing more, and after the listen window the dialplan waits for a result.
	   While a phrase is held, the filler is ignored and the hold keeps waiting for its rest (it has its own timer). */
	if (has_text && vosk_final_only_fillers(text)) {
		/* 2026-12-14: with the no-input timeout on, a filler-only final ("okay", "can you", "the" from line noise) is
		   dropped and the listen goes on: the command may still follow ("can you ... join thirty six"); if nothing
		   real is said, no-input-timeout-ms ends the listen as silence. */
		int keep = !vosk->held && globals.no_input_timeout_ms > 0 && !vosk->speech_seen;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "mod_vosk: filler-only final '%s' %s\n", text,
						  vosk->held ? "ignored (phrase held)" : keep ? "ignored (listening on)" : "treated as silence");
		cJSON_Delete(root);
		switch_safe_free(vosk->result);
		switch_safe_free(vosk->last_partial);
		vosk->last_partial_time = 0;
		if (vosk->held) return vosk_held_wait_locked(vosk);
		if (keep) return SWITCH_STATUS_FALSE;
		vosk->result = switch_safe_strdup("{\"text\":\"\"}");
		vosk->result_ready = 1;
		return SWITCH_STATUS_SUCCESS;
	}

	if (!vosk->held) {
		/* As before: a complete, empty or unparsable final ends the listen */
		if (!has_text || globals.endpoint_incomplete_ms <= 0 || !vosk_phrase_incomplete(text)) {
			if (root) cJSON_Delete(root);
			vosk->result_ready = 1;
			return SWITCH_STATUS_SUCCESS;
		}
		vosk->held = root;
		root = NULL;
	} else if (has_text) {
		/* Append the text, and the word confidences when both parts have them */
		char *joined = vosk_join_phrase(vosk_held_text(vosk), text);
		cJSON *words = cJSON_GetObjectItem(root, "result");
		cJSON *held_words = cJSON_GetObjectItem(vosk->held, "result");

		if (joined) {
			cJSON_ReplaceItemInObject(vosk->held, "text", cJSON_CreateString(joined));
			free(joined);
		}
		if (words && held_words) {
			while (cJSON_GetArraySize(words) > 0) cJSON_AddItemToArray(held_words, cJSON_DetachItemFromArray(words, 0));
		} else if (held_words) {
			cJSON_DeleteItemFromObject(vosk->held, "result");
		}
	}
	/* (an empty final while holding: still waiting for the rest) */
	if (root) cJSON_Delete(root);

	/* Consumed: the partials of the next part may follow */
	switch_safe_free(vosk->result);
	switch_safe_free(vosk->last_partial);
	vosk->last_partial_time = 0;

	if (!vosk_phrase_incomplete(vosk_held_text(vosk))) return vosk_release_held_locked(vosk, "completed");

	vosk->held_time = switch_micro_time_now();
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "mod_vosk: server ended an unfinished phrase, waiting up to %dms for the rest: '%s'\n",
					  globals.endpoint_incomplete_ms, vosk_held_text(vosk) ? vosk_held_text(vosk) : "");
	return SWITCH_STATUS_FALSE;
}

/* 2026-12-14: 1 when the text holds speech: at least one word that is not an endpoint-ignore-word ([unk] counts) */
static int vosk_text_is_speech(const char *text)
{
	if (zstr(text)) return 0;
	if (strstr(text, "[unk]")) return 1;
	return !vosk_phrase_only_fillers(text);
}

/* 2026-12-14: note speech in the current result (partial or final); end a listen with no speech after no-input-timeout-ms.
   SUCCESS = the listen ends now with an empty result (silence) */
static switch_status_t vosk_no_input_locked(vosk_t *vosk)
{
	if (vosk->result && !vosk->speech_seen) {
		cJSON *root = cJSON_Parse(vosk->result);
		const char *t = NULL;
		if (root) t = cJSON_HasObjectItem(root, "partial") ? cJSON_GetObjectCstr(root, "partial") : cJSON_GetObjectCstr(root, "text");
		if (vosk_text_is_speech(t)) vosk->speech_seen = 1;
		if (root) cJSON_Delete(root);
	}
	if (vosk->held) vosk->speech_seen = 1;
	if (vosk->speech_seen || globals.no_input_timeout_ms <= 0 || !vosk->listen_start) return SWITCH_STATUS_FALSE;
	if ((switch_micro_time_now() - vosk->listen_start) <= (switch_time_t)globals.no_input_timeout_ms * 1000) return SWITCH_STATUS_FALSE;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "mod_vosk: no speech in %dms (no-input-timeout-ms): listen ends as silence\n",
					  globals.no_input_timeout_ms);
	switch_safe_free(vosk->result);
	switch_safe_free(vosk->last_partial);
	vosk->last_partial_time = 0;
	vosk->result = switch_safe_strdup("{\"text\":\"\"}");
	vosk->result_ready = 1;
	vosk->listen_start = 0;   /* once per listen */
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t vosk_check_results_locked(vosk_t *vosk)
{
	if (vosk->result && vosk->result_ready) return SWITCH_STATUS_SUCCESS;
	if (vosk_no_input_locked(vosk) == SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_SUCCESS;
	if (!vosk->result) return vosk_held_wait_locked(vosk);
	if (strstr(vosk->result, "\"text\":\"\"")) return SWITCH_STATUS_FALSE;

	if (!strstr(vosk->result, "\"partial\"")) { return vosk_server_final_locked(vosk); }

	if (strstr(vosk->result, "\"partial\":\"\"")) { return vosk_held_wait_locked(vosk); }

	if (vosk->last_partial_time > 0) {
		switch_time_t now = switch_micro_time_now();
		cJSON *root = cJSON_Parse(vosk->result);
		const char *partial_phrase =
			(root && cJSON_HasObjectItem(root, "partial")) ? cJSON_GetObjectCstr(root, "partial") : NULL;
		char *phrase;

		/* Nothing heard yet: no forced final. The server pretty-prints ("partial" : ""), so the empty-partial
		 * test above never matched, and during silence an empty "final" was forced on every 20 ms partial
		 * (4,488 "forced final: ''" log lines 23-30 Nov). */
		if (!partial_phrase || !*partial_phrase) {
			if (root) cJSON_Delete(root);
			return vosk_held_wait_locked(vosk);
		}

		/* Only filler words so far ("the" from the lgraph model on line noise): not speech, no forced final. Real words
		 * extend the partial; silence lets the listen window run out as before. */
		if (vosk_phrase_only_fillers(partial_phrase)) {
			if (root) cJSON_Delete(root);
			return vosk_held_wait_locked(vosk);
		}

		/* The whole phrase so far: a held part + this partial */
		phrase = vosk_join_phrase(vosk_held_text(vosk), partial_phrase);
		if (!phrase) {
			cJSON_Delete(root);
			return SWITCH_STATUS_FALSE;
		}

		/* Short timeout for a complete phrase; longer while the phrase obviously continues
		 * ("conference thirty" ... "six"), so a natural pause no longer cuts the number short.
		 * A real final from the Vosk server (with word confidences) still wins whenever it comes first. */
		int incomplete = globals.endpoint_incomplete_ms > globals.endpoint_silence_ms && vosk_phrase_incomplete(phrase);
		int wait_ms = incomplete ? globals.endpoint_incomplete_ms : globals.endpoint_silence_ms;

		if ((now - vosk->last_partial_time) > (switch_time_t)wait_ms * 1000) {
			char *forced_final = vosk_text_json(phrase);

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "mod_vosk: %dms endpoint (%s phrase) forced final: '%s'\n", wait_ms,
							  incomplete ? "unfinished" : "complete", phrase);
			if (forced_final) {
				switch_safe_free(vosk->result);
				vosk->result = forced_final;
				vosk->result_ready = 1;
				if (vosk->held) {
					cJSON_Delete(vosk->held);
					vosk->held = NULL;
					vosk->held_time = 0;
				}
				free(phrase);
				cJSON_Delete(root);
				return SWITCH_STATUS_SUCCESS;
			}
		}
		free(phrase);
		if (root) cJSON_Delete(root);
	}

	return SWITCH_STATUS_FALSE;
}

static switch_status_t vosk_asr_check_results(switch_asr_handle_t *ah, switch_asr_flag_t *flags)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;
	switch_status_t ret;

	switch_mutex_lock(vosk->mutex);
	ret = vosk_check_results_locked(vosk);
	switch_mutex_unlock(vosk->mutex);

	return ret;
}

/* -------------------------------------------------------------------------
 * vosk_asr_get_results
 * ---------------------------------------------------------------------- */
static switch_status_t vosk_asr_get_results(switch_asr_handle_t *ah, char **xmlstr, switch_asr_flag_t *flags)
{
	vosk_t *vosk = (vosk_t *)ah->private_info;
	switch_status_t ret;

	switch_mutex_lock(vosk->mutex);
	if (!vosk->result) {
		switch_mutex_unlock(vosk->mutex);
		return SWITCH_STATUS_FALSE;
	}

	if (globals.return_json) {
		*xmlstr = switch_safe_strdup(vosk->result);
		ret = strstr(vosk->result, "\"partial\"") ? SWITCH_STATUS_MORE_DATA : SWITCH_STATUS_SUCCESS;
	} else {
		cJSON *root = cJSON_Parse(vosk->result);
		if (root && cJSON_HasObjectItem(root, "text")) {
			*xmlstr = switch_safe_strdup(cJSON_GetObjectCstr(root, "text"));
			ret = SWITCH_STATUS_SUCCESS;
		} else if (root && cJSON_HasObjectItem(root, "partial")) {
			*xmlstr = switch_safe_strdup(cJSON_GetObjectCstr(root, "partial"));
			ret = SWITCH_STATUS_MORE_DATA;
		} else {
			ret = SWITCH_STATUS_GENERR;
		}
		if (root) cJSON_Delete(root);
	}

	switch_safe_free(vosk->result);
	vosk->result = NULL;
	vosk->result_ready = 0;
	if (vosk->held) {
		cJSON_Delete(vosk->held);
		vosk->held = NULL;
		vosk->held_time = 0;
	}

	switch_safe_free(vosk->last_partial);
	vosk->last_partial = NULL;
	vosk->last_partial_time = 0;
	/* a result was handed over: a further utterance on this handle starts its own no-input timer */
	vosk->listen_start = switch_micro_time_now();
	vosk->speech_seen = 0;

	switch_mutex_unlock(vosk->mutex);
	return ret;
}

/* -------------------------------------------------------------------------
 * Configuration
 * ---------------------------------------------------------------------- */

static void set_global_str(char **dst, const char *val)
{
	char *copy = switch_safe_strdup(val);
	if (!copy) return;
	switch_safe_free(*dst);
	*dst = copy;
}

/* 2026-12-28: built-in lists. vosk.conf.xml can add words, not take these away: an upgrade keeps the site's file, and an
   older file without "airlock" cut "airlock two" to "airlock". */
#define VOSK_BUILTIN_INCOMPLETE_WORDS \
	"conference channel connect join switch go to with in set volume mic mike microphone headset headsets headphone headphones earpiece reset turn what call get no ear current airlock air lock pre conferences twenty thirty forty fifty sixty seventy eighty ninety"
#define VOSK_BUILTIN_ALIAS_WORDS "airlock lock"

/* Add the built-in words missing from the configured list (" w1 w2 ", padded with spaces, lower case) */
static void add_builtin_words(char **list, const char *builtin, const char *name)
{
	char buf[512], key[72], added[512] = "", *tok, *save = NULL;

	if (!*list) set_global_str(list, " ");
	switch_copy_string(buf, builtin, sizeof(buf));
	for (tok = strtok_s(buf, " ", &save); tok; tok = strtok_s(NULL, " ", &save)) {
		char *joined;
		switch_snprintf(key, sizeof(key), " %s ", tok);
		if (!*list || strstr(*list, key)) continue;
		joined = switch_mprintf("%s%s ", *list, tok);
		if (!joined) continue;
		set_global_str(list, joined);
		switch_safe_free(joined);
		switch_snprintf(added + strlen(added), sizeof(added) - strlen(added), " %s", tok);
	}
	if (*added) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
						  "mod_vosk: %s in vosk.conf.xml is missing or from an older version; built-in words added:%s\n", name, added);
	}
}

static switch_status_t load_config(void)
{
	char *cf = "vosk.conf";
	switch_xml_t cfg, xml = NULL, param, settings;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	globals.no_input_timeout_ms = -1; /* missing from vosk.conf = the built-in default (below) */
	if (!(xml = switch_xml_open_cfg(cf, &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_vosk: vosk.conf not found, using defaults\n");
		status = SWITCH_STATUS_FALSE;
		goto done;
	}
	if ((settings = switch_xml_child(cfg, "settings"))) {
		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			char *var = (char *)switch_xml_attr_soft(param, "name");
			char *val = (char *)switch_xml_attr_soft(param, "value");
			if (!strcasecmp(var, "debug-pcm")) globals.debug_pcm = atoi(val);
			if (!strcasecmp(var, "server-url")) set_global_str(&globals.server_url, val);
			if (!strcasecmp(var, "return-json")) globals.return_json = atoi(val);
			if (!strcasecmp(var, "auto-reload")) globals.auto_reload = atoi(val);
			if (!strcasecmp(var, "endpoint-silence-ms")) globals.endpoint_silence_ms = atoi(val);
			if (!strcasecmp(var, "endpoint-incomplete-ms")) globals.endpoint_incomplete_ms = atoi(val);
			if (!strcasecmp(var, "endpoint-incomplete-words")) {
				char *padded = switch_mprintf(" %s ", val);
				char *c;
				for (c = padded; c && *c; c++) *c = (*c == ',') ? ' ' : (char)tolower((unsigned char)*c);
				set_global_str(&globals.endpoint_incomplete_words, padded);
				switch_safe_free(padded);
			}
			if (!strcasecmp(var, "endpoint-ignore-words")) {
				char *padded = switch_mprintf(" %s ", val);
				char *c;
				for (c = padded; c && *c; c++) *c = (*c == ',') ? ' ' : (char)tolower((unsigned char)*c);
				set_global_str(&globals.endpoint_ignore_words, padded);
				switch_safe_free(padded);
			}
			if (!strcasecmp(var, "no-input-timeout-ms")) globals.no_input_timeout_ms = atoi(val);
			if (!strcasecmp(var, "endpoint-alias-words")) {
				char *padded = switch_mprintf(" %s ", val);
				char *c;
				for (c = padded; c && *c; c++) *c = (*c == ',') ? ' ' : (char)tolower((unsigned char)*c);
				set_global_str(&globals.endpoint_alias_words, padded);
				switch_safe_free(padded);
			}
			if (!strcasecmp(var, "speech-complete-timeout")) globals.speech_complete_timeout = atoi(val);
			if (!strcasecmp(var, "min-confidence")) globals.min_confidence = (float)atof(val);
			if (!strcasecmp(var, "vad-mode")) globals.vad_mode = atoi(val);
		}
	}

	// Read the raw CDATA block directly
	switch_xml_t grammar_node = switch_xml_child(cfg, "grammar");
	if (grammar_node) { set_global_str(&globals.recognition_words, switch_xml_txt(grammar_node)); }

done:
	if (!globals.server_url) set_global_str(&globals.server_url, "ws://127.0.0.1:2700");
	if (globals.endpoint_silence_ms <= 0) { globals.endpoint_silence_ms = 400; }
	if (globals.endpoint_incomplete_ms <= 0) { globals.endpoint_incomplete_ms = 1800; }
	add_builtin_words(&globals.endpoint_incomplete_words, VOSK_BUILTIN_INCOMPLETE_WORDS, "endpoint-incomplete-words");
	if (!globals.endpoint_ignore_words) {
		/* fillers the large models return on noise; none is a command on its own */
		set_global_str(&globals.endpoint_ignore_words, " the a an uh um ah er hm please now okay ok thanks thank you hey hi hello so just can could would will i want like i'd take me put on let's yes yeah sure well right ");
	}
	add_builtin_words(&globals.endpoint_alias_words, VOSK_BUILTIN_ALIAS_WORDS, "endpoint-alias-words");
	/* no-input-timeout-ms: missing = 11000 (the 10 s listen window + 1 s); an explicit 0 turns it off */
	if (globals.no_input_timeout_ms < 0) globals.no_input_timeout_ms = 11000;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "mod_vosk: endpoint %dms, %dms while unfinished (lead words:%s), not speech on their own:%s, alias words:%s, no-input timeout %dms\n",
					  globals.endpoint_silence_ms, globals.endpoint_incomplete_ms, globals.endpoint_incomplete_words,
					  globals.endpoint_ignore_words, globals.endpoint_alias_words, globals.no_input_timeout_ms);
	if (!globals.recognition_words) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "mod_vosk: 'grammar' missing from XML. Using hardcoded production defaults.\n");

		set_global_str(&globals.recognition_words,
					   "\"up\", \"down\", \"louder\", \"softer\", \"volume\", \"go\", \"to\", \"go to\", "
					   "\"conference\", \"switch\", \"switch to\", "
					   "\"connect\", \"connect to\", \"connect with\", \"join\", \"in\", \"with\", \"join in\", "
					   "\"join with\", \"disconnect\", \"leave\", "
					   "\"no\", \"no conference\", \"twenty\", \"thirty\", \"forty\", \"fifty\", \"sixty\", "
					   "\"seventy\", \"eighty\", \"ninety\", \"pre\",\"vault\",\"pre-vault\","
					   "\"one\", \"two\", \"three\", \"four\", \"five\", \"six\", \"seven\", \"eight\", \"nine\", "
					   "\"27\", \"28\", \"29\", \"30\", \"31\", \"32\", \"33\", \"34\", \"35\", \"36\", \"37\", "
					   "\"38\", \"39\", \"40\", "
					   "\"41\", \"42\", \"43\", \"44\", \"45\", \"46\", \"47\", \"48\", \"49\", \"50\", \"51\", "
					   "\"52\", \"53\", \"54\", "
					   "\"55\", \"56\", \"57\", \"58\", \"59\", \"60\", \"61\", \"62\", \"63\", \"64\", \"65\", "
					   "\"66\", \"67\", \"68\", "
					   "\"69\", \"70\", \"71\", \"72\", \"73\", \"74\", \"75\", \"76\", \"77\", \"78\", \"79\", "
					   "\"80\", \"81\", \"82\", "
					   "\"83\", \"84\", \"85\", \"86\", \"87\", \"88\", \"89\", \"90\", \"91\", \"92\", \"93\", "
					   "\"94\", \"95\", \"96\", "
					   "\"97\", \"98\", \"99\", \"[unk]\"");
	}

	if (!globals.server_ip) globals.server_ip = switch_core_strdup(globals.pool, "127.0.0.1");
	globals.server_port = 2700;
	if (xml) switch_xml_free(xml);
	return status;
}

static void do_load(void)
{
	switch_mutex_lock(MUTEX);
	globals.debug_pcm = 0; // default
	load_config();
	switch_mutex_unlock(MUTEX);
}

static void event_handler(switch_event_t *event)
{
	if (globals.auto_reload) do_load();
}

/* -------------------------------------------------------------------------
 * Module lifecycle
 * ---------------------------------------------------------------------- */
SWITCH_MODULE_LOAD_FUNCTION(mod_vosk_load)
{
	switch_asr_interface_t *asr_interface;

	globals.pool = pool;
	switch_mutex_init(&MUTEX, SWITCH_MUTEX_NESTED, globals.pool);
	vosk_fir_design(); /* once, before any session can feed audio */

	if (switch_event_bind_removable(modname, SWITCH_EVENT_RELOADXML, NULL, event_handler, NULL, &NODE) !=
		SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_vosk_load: event bind failed\n");
	}

	do_load();
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	asr_interface = switch_loadable_module_create_interface(*module_interface, SWITCH_ASR_INTERFACE);
	asr_interface->interface_name = "vosk";
	asr_interface->asr_open = vosk_asr_open;
	asr_interface->asr_close = vosk_asr_close;
	asr_interface->asr_load_grammar = vosk_asr_load_grammar;
	asr_interface->asr_unload_grammar = vosk_asr_unload_grammar;
	asr_interface->asr_resume = vosk_asr_resume;
	asr_interface->asr_pause = vosk_asr_pause;
	asr_interface->asr_feed = vosk_asr_feed;
	asr_interface->asr_check_results = vosk_asr_check_results;
	asr_interface->asr_get_results = vosk_asr_get_results;
	asr_interface->asr_start_input_timers = vosk_asr_start_input_timers;
	asr_interface->asr_text_param = vosk_asr_text_param;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "mod_vosk loaded. Version %s, server %s, 48->16 kHz FIR %d taps (Kaiser beta %.1f, cutoff %.0f Hz), "
					  "despike threshold %d, audio retention per call (asr_json_param_vosk_save_audio)\n",
					  version_date, globals.server_url, VOSK_FIR_TAPS, VOSK_FIR_KAISER_BETA, VOSK_FIR_CUTOFF_HZ,
					  DESPIKE_THRESH);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_vosk_shutdown)
{
	switch_event_unbind(&NODE);

	switch_mutex_lock(MUTEX);
	switch_safe_free(globals.server_url);
	switch_safe_free(globals.recognition_words);
	switch_safe_free(globals.endpoint_incomplete_words);
	switch_safe_free(globals.endpoint_ignore_words);
	switch_safe_free(globals.endpoint_alias_words);
	switch_mutex_unlock(MUTEX);

	return SWITCH_STATUS_UNLOAD;
}