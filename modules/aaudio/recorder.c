/**
 * @file aaudio/recorder.c  AAudio audio driver for Android
 *
 * Copyright (C) 2024 Juha Heinanen
 * Copyright (C) 2024 Sebastian Reimers
 */

#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

#include <re.h>
#include <re_atomic.h>
#include <rem.h>
#include <baresip.h>

#include "aaudio.h"


struct ausrc_st {
	AAudioStream *recorderStream;
	ausrc_read_h *rh;
	void *arg;
	struct ausrc_prm src_prm;
	ausrc_error_h *errh;
	void   *sampv;
	size_t  sampsz;
	size_t  sampc;
	uint64_t samps;
	int32_t device_id;
	RE_ATOMIC bool shutdown;
	RE_ATOMIC bool restarting;
};


/* owned by the restart, so that a cancel does not release st */
struct restart {
	struct ausrc_st *st;
};


static int open_recorder_stream(struct ausrc_st *st);


static void ausrc_destructor(void *arg)
{
	struct ausrc_st *st = arg;

	info("aaudio: recorder: closing stream\n");

	re_atomic_rlx_set(&st->shutdown, true);

	re_thread_async_cancel((intptr_t)st);

	if (st->recorderStream) {
		AAudioStream_close(st->recorderStream);
		st->recorderStream = NULL;
	}

	/* cancel a restart queued by the error callback during the close */
	re_thread_async_cancel((intptr_t)st);

	mem_deref(st->sampv);
	st->rh = NULL;
	st->errh = NULL;
}


/**
 * For an input stream, this function should read and process numFrames of
 * data from the audioData buffer. The data in the audioData buffer must not
 * be modified directly. Instead, it should be copied to another buffer
 * before doing any modification. Note that numFrames can vary unless
 * AAudioStreamBuilder_setFramesPerDataCallback() is called. Not currently
 * called.
 */
 static int dataCallback(AAudioStream *stream, void *userData,
			 void *audioData, int32_t numFrames) {
	(void)stream;
	struct ausrc_st *st = userData;
	struct auframe af;

	size_t sampc = 0;

	sampc = numFrames;
	if (sampc > st->sampc) {
		st->sampv = mem_realloc(st->sampv, st->sampsz * sampc);
		st->sampc = sampc;
	}

	if (!st->sampv)
		return ENOMEM;

	auframe_init(&af, st->src_prm.fmt, st->sampv, sampc,
		     st->src_prm.srate, st->src_prm.ch);

	memcpy(st->sampv, audioData, auframe_size(&af) * af.ch);

	af.timestamp = st->samps * AUDIO_TIMEBASE /
		       (st->src_prm.srate * st->src_prm.ch);
	st->samps += sampc;
	st->rh(&af, st->arg);

	return 0;
}


static int restart_recorder_work(void *arg) {
	struct restart *rs = arg;
	struct ausrc_st *st = rs->st;
	aaudio_result_t result;

	if (re_atomic_rlx(&st->shutdown)) {
		re_atomic_rlx_set(&st->restarting, false);
		return ECANCELED;
	}

	if (st->recorderStream) {
		AAudioStream_close(st->recorderStream);
		st->recorderStream = NULL;
	}

	result = open_recorder_stream(st);
	if (result != AAUDIO_OK) {
		re_atomic_rlx_set(&st->restarting, false);
		warning("aaudio: recorder: failed to open stream\n");
		return ENODEV;
	}

	return 0;
}


static void restart_recorder_done(int err, void *arg) {
	struct restart *rs = arg;
	struct ausrc_st *st = rs->st;
	aaudio_result_t result;

	mem_deref(rs);

	if (re_atomic_rlx(&st->shutdown)) {
		re_atomic_rlx_set(&st->restarting, false);
		return;
	}

	if (err) {
		re_atomic_rlx_set(&st->restarting, false);
		warning("aaudio: recorder: open failed: %m\n", err);
		return;
	}

	result = AAudioStream_requestStart(st->recorderStream);
	if (result != AAUDIO_OK)
		warning("aaudio: recorder: failed to start stream\n");
	else
		info("aaudio: recorder: stream started\n");

	re_atomic_rlx_set(&st->restarting, false);
}


static void errorCallback(AAudioStream *stream, void *userData,
			  aaudio_result_t error) {
	struct ausrc_st *st = userData;
	struct restart *rs;
	(void)error;
	int res;

	aaudio_stream_state_t streamState = AAudioStream_getState(stream);
	if (streamState == AAUDIO_STREAM_STATE_DISCONNECTED) {
		info("aaudio: recorder: stream disconnected\n");

		if (re_atomic_rlx(&st->shutdown))
			return;

		if (re_atomic_exchange(&st->restarting, true,
				       re_memory_order_relaxed))
			return;

		rs = mem_zalloc(sizeof(*rs), NULL);
		if (!rs) {
			re_atomic_rlx_set(&st->restarting, false);
			warning("aaudio: recorder: error queueing task: %m\n",
				ENOMEM);
			return;
		}

		rs->st = st;

		res = re_thread_async_id((intptr_t)st, restart_recorder_work,
					 restart_recorder_done, rs);
		if (res) {
			mem_deref(rs);
			re_atomic_rlx_set(&st->restarting, false);
			warning("aaudio: recorder: error queueing task: %m\n",
				res);
		}
	}
}


static int open_recorder_stream(struct ausrc_st *st) {

	AAudioStreamBuilder *builder;
	aaudio_result_t result;
	int32_t device_id = st->device_id;
	bool fallback = false;

 retry:
	result = AAudio_createStreamBuilder(&builder);
	if (result != AAUDIO_OK) {
		warning("aaudio: recorder: failed to create stream builder: "
			"error %s\n", AAudio_convertResultToText(result));
		return result;
	}

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
	AAudioStreamBuilder_setSharingMode(builder,
		AAUDIO_SHARING_MODE_SHARED);
	AAudioStreamBuilder_setSampleRate(builder, st->src_prm.srate);
	AAudioStreamBuilder_setChannelCount(builder, st->src_prm.ch);
	AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setSessionId(builder, AAUDIO_SESSION_ID_ALLOCATE);
	AAudioStreamBuilder_setUsage(builder,
		AAUDIO_USAGE_VOICE_COMMUNICATION);
	AAudioStreamBuilder_setPerformanceMode(builder,
		AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
	AAudioStreamBuilder_setInputPreset(builder,
		AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION);
	if (device_id >= 0)
		AAudioStreamBuilder_setDeviceId(builder, device_id);
	AAudioStreamBuilder_setDataCallback(builder, &dataCallback, st);
	AAudioStreamBuilder_setErrorCallback(builder, &errorCallback, st);

	result = AAudioStreamBuilder_openStream(builder, &st->recorderStream);
	if (result != AAUDIO_OK) {
		AAudioStreamBuilder_delete(builder);

		if (device_id >= 0 && !fallback) {
			warning("aaudio: recorder: device %d unavailable, "
				"falling back to default\n", device_id);
			device_id = -1;
			fallback = true;
			goto retry;
		}

		warning("aaudio: recorder: failed to open stream: error %s\n",
			AAudio_convertResultToText(result));
		return result;
	}

	if (fallback)
		info("aaudio: recorder: fell back to default device\n");

	info("aaudio: recorder: opened stream with direction %d, "
	     "sharing mode %d, sample rate %d, format %d, sessionId %d, "
	     "input preset %d, usage %d, performance mode %d\n",
	     AAudioStream_getDirection(st->recorderStream),
	     AAudioStream_getSharingMode(st->recorderStream),
	     AAudioStream_getSampleRate(st->recorderStream),
	     AAudioStream_getFormat(st->recorderStream),
	     AAudioStream_getSessionId(st->recorderStream),
	     AAudioStream_getInputPreset(st->recorderStream),
	     AAudioStream_getUsage(st->recorderStream),
	     AAudioStream_getPerformanceMode(st->recorderStream));

	AAudioStreamBuilder_delete(builder);

	AAudioStream_setBufferSizeInFrames(st->recorderStream,
		AAudioStream_getFramesPerBurst(st->recorderStream) * 2);
	int32_t bufferCapacity =
		AAudioStream_getBufferCapacityInFrames(st->recorderStream);
	int32_t bufferSize = AAudioStream_getBufferSizeInFrames(
		st->recorderStream);
	info("aaudio: recorder: buffer capacity: %d, buffer size: %d\n",
	     bufferCapacity,  bufferSize);

	return AAUDIO_OK;
}


int aaudio_recorder_alloc(struct ausrc_st **stp, const struct ausrc *as,
			  struct ausrc_prm *prm, const char *dev,
			  ausrc_read_h *rh, ausrc_error_h *errh, void *arg)
{
	struct ausrc_st *st;
	aaudio_result_t result;

	if (!stp || !as || !prm || !rh)
		return EINVAL;

	info ("aaudio: recorder: opening recorder(%u Hz, %d channels,"
	      "device '%s')\n", prm->srate, prm->ch, dev);

	if (prm->fmt != AUFMT_S16LE) {
		warning("aaudio: recorder: unsupported sample format (%s)\n",
			aufmt_name((enum aufmt)prm->fmt));
		return ENOTSUP;
	}

	if (prm->ch != 1) {
		warning("aaudio: recorder: unsupported channel count (%u)\n",
			prm->ch);
		return ENOTSUP;
	}

	st = mem_zalloc(sizeof(*st), ausrc_destructor);
	if (!st)
		return ENOMEM;

	st->src_prm = *prm;

	/*
	 * Parse device id from the <device> field of audio_source config
	 * (e.g. "audio_source aaudio,7").  "default" or empty means -1
	 * (let AAudio pick the default device).
	 */
	if (str_isset(dev) && str_casecmp(dev, "default") != 0) {
		char *endptr;
		long val = strtol(dev, &endptr, 10);
		if (endptr == dev || *endptr != '\0' || val < 0 ||
		    val > INT32_MAX) {
			warning("aaudio: recorder: invalid device id "
				"'%s', using default\n", dev);
			st->device_id = -1;
		}
		else
			st->device_id = (int32_t)val;
	}
	else
		st->device_id = -1;

	info("aaudio: recorder: using device id %d\n", st->device_id);

	st->sampsz = aufmt_sample_size(prm->fmt);
	st->sampc  = prm->ptime * prm->ch * prm->srate / 1000;
	st->samps  = 0;
	st->sampv  = mem_zalloc(st->sampsz * st->sampc, NULL);
	if (!st->sampv) {
		result = ENOMEM;
		goto out;
	}

	st->rh   = rh;
	st->errh = errh;
	st->arg  = arg;

	result = open_recorder_stream(st);
	if (result != AAUDIO_OK)
		goto out;

	result = AAudioStream_requestStart(st->recorderStream);
	if (result != AAUDIO_OK) {
		warning("aaudio: recorder: failed to start stream\n");
		goto out;
	}

	module_event("aaudio", "recorder sessionid", NULL, NULL, "%d",
		     AAudioStream_getSessionId(st->recorderStream));

	info("aaudio: recorder: stream started\n");

  out:
	if (result != AAUDIO_OK)
		mem_deref(st);
	else
		*stp = st;

	return result;
}
