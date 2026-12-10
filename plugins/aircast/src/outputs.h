// Multistream (B10): extra RTMP destinations that reuse the main stream's encoders, so one encode
// feeds N pushes. The main OBS stream output stays destination 1; these are destinations 2..N.
#pragma once
#include "camera_source.h"

#include <obs.h>

namespace aircast {
// targets: [{ id, name?, server, key }]. Refused while any target is live.
bool outputs_set(obs_data_array_t *targets, std::string &error);
// Starts every configured target on the running main stream's encoders.
bool outputs_start(std::string &error);
void outputs_stop();
void outputs_list(obs_data_t *res); // { targets: [{ id, name, server, state, error }] }
void outputs_set_emitter(EventEmitter emit); // event "output_state" { id, state, error }
void outputs_shutdown();
} // namespace aircast
