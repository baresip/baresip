/**
 * @file aec.cpp  WebRTC Acoustic Echo Cancellation (AEC)
 *
 * Copyright (C) 2010 Alfred E. Heggestad
 */

#include <re.h>
#include <rem.h>
#include <baresip.h>
#include "aec.h"


/**
 * @defgroup webrtc_aec webrtc_aec
 *
 * Acoustic Echo Cancellation (AEC) using WebRTC SDK.
 *
 * Configuration options:
 *
 \verbatim
  webrtc_aec_extended_filter {yes,no} # Enable extended_filter
  webrtc_aec_ns {off,low,moderate,high,veryhigh}  # Noise suppression
                                        # (default off)
  webrtc_aec_agc {yes,no}               # Gain controller (default yes)
  webrtc_aec_agc_mode {adaptive,fixed}  # Digital AGC mode (default adaptive)
  webrtc_aec_agc_target_level {0-31}    # Target level in -dBFS (default 3)
  webrtc_aec_agc_compression_gain {0-90} # Max gain in dB (default 9)
  webrtc_aec_agc_limiter {yes,no}       # Enable limiter (default yes)

  Setting webrtc_aec_agc_mode, webrtc_aec_agc_target_level or
  webrtc_aec_agc_compression_gain disables the analog gain controller,
  which otherwise overrides these digital settings.
 \endverbatim
 *
 * This code is experimental.
 *
 * Reference:
 *
 *     https://webrtc.org/native-code/
 */


using namespace webrtc;

using NsLevel = AudioProcessing::Config::NoiseSuppression::Level;
using AgcMode = AudioProcessing::Config::GainController1::Mode;

static bool webrtc_aec_extended_filter;

static constexpr uint32_t agc_target_level_max = 31;
static constexpr uint32_t agc_compression_gain_max = 90;

static struct {
	bool ns = false;
	NsLevel ns_level = NsLevel::kModerate;
	bool agc = true;
	AgcMode agc_mode = AgcMode::kAdaptiveDigital;
	uint32_t agc_target_level = 3;
	uint32_t agc_compression_gain = 9;
	bool agc_limiter = true;
	bool agc_analog = true;
} cfg;

static void aec_destructor(void *arg)
{
	struct aec *st = (struct aec *)arg;

	if (st->inst)
		delete st->inst;

	mtx_destroy(&st->mutex);
}


int webrtc_aec_alloc(struct aec **stp, void **ctx, struct aufilt_prm *prm)
{
	struct aec *aec;
	int err = 0;
	Config config;
	AudioProcessing::Config processing;

	if (!stp || !ctx || !prm)
		return EINVAL;

	if (prm->ch > MAX_CHANNELS) {
		warning("webrtc_aec: unsupported channels (%u > %u)\n",
			prm->ch, MAX_CHANNELS);
		return ENOTSUP;
	}

	if (*ctx) {
		aec = (struct aec *)*ctx;

		if (prm->srate != aec->srate) {

			warning("webrtc_aec: srate mismatch\n");
			return ENOTSUP;
		}

		*stp = (struct aec *)mem_ref(*ctx);
		return 0;
	}

	aec = (struct aec *)mem_zalloc(sizeof(*aec), aec_destructor);
	if (!aec)
		return ENOMEM;

	aec->srate = prm->srate;
	aec->ch    = prm->ch;

	err = mtx_init(&aec->mutex, mtx_plain) != thrd_success;
	if (err) {
		err = ENOMEM;
		goto out;
	}

	// NOTE: excluding channel count
	aec->blocksize  = prm->srate * BLOCKSIZE / 1000;

	info("webrtc_aec: creating shared state:"
	     " [%u Hz, %u channels, blocksize %u samples]\n",
	     prm->srate, prm->ch, aec->blocksize);

	aec->inst = AudioProcessingBuilder().Create();
	if (!aec->inst) {
		err = ENODEV;
		goto out;
	}

	processing.echo_canceller.enabled = true;
	processing.echo_canceller.mobile_mode = false;
	processing.noise_suppression.enabled = cfg.ns;
	processing.noise_suppression.level = cfg.ns_level;
	processing.gain_controller1.enabled = cfg.agc;
	processing.gain_controller1.mode = cfg.agc_mode;
	processing.gain_controller1.target_level_dbfs =
		(int)cfg.agc_target_level;
	processing.gain_controller1.compression_gain_db =
		(int)cfg.agc_compression_gain;
	processing.gain_controller1.enable_limiter = cfg.agc_limiter;
	processing.gain_controller1.analog_gain_controller.enabled =
		cfg.agc_analog;
	aec->inst->ApplyConfig(processing);

 out:
	if (err)
		mem_deref(aec);
	else {
		*stp = aec;
		*ctx = aec;
	}

	return err;
}


static struct aufilt webrtc_aec = {
	.name    = "webrtc_aec",
	.encupdh = webrtc_aec_encode_update,
	.ench    = webrtc_aec_encode,
	.decupdh = webrtc_aec_decode_update,
	.dech    = webrtc_aec_decode
};

static int parse_ns(const char *str, bool *enabled, NsLevel *level)
{
	if (!str_casecmp(str, "off")) {
		*enabled = false;
		return 0;
	}

	if (!str_casecmp(str, "low"))
		*level = NsLevel::kLow;
	else if (!str_casecmp(str, "moderate"))
		*level = NsLevel::kModerate;
	else if (!str_casecmp(str, "high"))
		*level = NsLevel::kHigh;
	else if (!str_casecmp(str, "veryhigh"))
		*level = NsLevel::kVeryHigh;
	else
		return EINVAL;

	*enabled = true;
	return 0;
}

static void read_config(void)
{
	struct conf *conf = conf_cur();
	char buf[16];
	uint32_t v;

	conf_get_bool(conf, "webrtc_aec_agc", &cfg.agc);
	conf_get_bool(conf, "webrtc_aec_agc_limiter", &cfg.agc_limiter);

	if (!conf_get_str(conf, "webrtc_aec_ns", buf, sizeof(buf))) {
		if (parse_ns(buf, &cfg.ns, &cfg.ns_level))
			warning("webrtc_aec: invalid ns '%s'\n", buf);
	}

	if (!conf_get_str(conf, "webrtc_aec_agc_mode", buf, sizeof(buf))) {
		if (!str_casecmp(buf, "adaptive")) {
			cfg.agc_mode = AgcMode::kAdaptiveDigital;
			cfg.agc_analog = false;
		}
		else if (!str_casecmp(buf, "fixed")) {
			cfg.agc_mode = AgcMode::kFixedDigital;
			cfg.agc_analog = false;
		}
		else {
			warning("webrtc_aec: invalid agc_mode '%s'\n", buf);
		}
	}

	if (!conf_get_u32(conf, "webrtc_aec_agc_target_level", &v)) {
		if (v <= agc_target_level_max) {
			cfg.agc_target_level = v;
			cfg.agc_analog = false;
		}
		else {
			warning("webrtc_aec: agc_target_level out of range "
				"(max %u)\n", agc_target_level_max);
		}
	}

	if (!conf_get_u32(conf, "webrtc_aec_agc_compression_gain", &v)) {
		if (v <= agc_compression_gain_max) {
			cfg.agc_compression_gain = v;
			cfg.agc_analog = false;
		}
		else {
			warning("webrtc_aec: agc_compression_gain out of "
				"range (max %u)\n", agc_compression_gain_max);
		}
	}
}

static int module_init(void)
{
	read_config();
	aufilt_register(baresip_aufiltl(), &webrtc_aec);

	struct conf *conf = conf_cur();
	conf_get_bool(
		conf,
		"webrtc_aec_extended_filter",
		&webrtc_aec_extended_filter
	);

	return 0;
}


static int module_close(void)
{
	aufilt_unregister(&webrtc_aec);
	return 0;
}


extern "C" const struct mod_export DECL_EXPORTS(webrtc_aec) = {
	"webrtc_aec",
	"aufilt",
	module_init,
	module_close
};
