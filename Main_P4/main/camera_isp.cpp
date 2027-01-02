#include "settings.h"

#include "esp_ipa.h"

extern "C" esp_err_t __real_esp_ipa_pipeline_process(esp_ipa_pipeline_handle_t handle, const esp_ipa_stats_t *stats,
                                                     const esp_ipa_sensor_t *sensor, esp_ipa_metadata_t *metadata);

/* Keep the automatic ISP pipeline running. Replace only the four user-controlled
 * color registers, through esp_video's existing ISP task and device lock. */
extern "C" esp_err_t __wrap_esp_ipa_pipeline_process(esp_ipa_pipeline_handle_t handle, const esp_ipa_stats_t *stats,
                                                     const esp_ipa_sensor_t *sensor, esp_ipa_metadata_t *metadata)
{
	const esp_err_t err = __real_esp_ipa_pipeline_process(handle, stats, sensor, metadata);
	if (err != ESP_OK) { return err; }

	static bool initialized;
	static CameraTuning previous;
	const CameraTuning tuning = settings_get_camera(false);
	if (!initialized || tuning.brightness != previous.brightness) { metadata->flags |= IPA_METADATA_FLAGS_BR; }
	if (!initialized || tuning.contrast != previous.contrast) { metadata->flags |= IPA_METADATA_FLAGS_CN; }
	if (!initialized || tuning.saturation != previous.saturation) { metadata->flags |= IPA_METADATA_FLAGS_ST; }
	if (!initialized || tuning.hue != previous.hue) { metadata->flags |= IPA_METADATA_FLAGS_HUE; }
	metadata->brightness = tuning.brightness;
	metadata->contrast = tuning.contrast;
	metadata->saturation = tuning.saturation;
	metadata->hue = tuning.hue;
	initialized = true;
	previous = tuning;
	return ESP_OK;
}
