#include "outputs.h"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace aircast {
namespace {

struct Target {
	std::string id, name, server, key;
	std::string state = "idle"; // idle · connecting · live · reconnecting · error
	std::string error;
};

std::mutex g_mu;
std::vector<Target> g_targets;
EventEmitter g_emit;

void emit_state(const std::string &id, const std::string &state, const std::string &error)
{
	EventEmitter e;
	{
		std::lock_guard lk(g_mu);
		for (auto &t : g_targets)
			if (t.id == id) {
				t.state = state;
				t.error = error;
			}
		e = g_emit;
	}
	if (!e)
		return;
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "id", id.c_str());
	obs_data_set_string(d, "state", state.c_str());
	obs_data_set_string(d, "error", error.c_str());
	e("output_state", d);
	obs_data_release(d);
}

// Signal param is a heap copy of the target id; freed in release_target.
const std::string &sig_id(void *p) { return *static_cast<std::string *>(p); }

void on_start(void *p, calldata_t *) { emit_state(sig_id(p), "live", ""); }
void on_reconnect(void *p, calldata_t *) { emit_state(sig_id(p), "reconnecting", ""); }
void on_reconnect_ok(void *p, calldata_t *) { emit_state(sig_id(p), "live", ""); }
void on_stop(void *p, calldata_t *cd)
{
	long long code = calldata_int(cd, "code");
	const char *last = calldata_string(cd, "last_error");
	if (code == OBS_OUTPUT_SUCCESS)
		emit_state(sig_id(p), "idle", "");
	else
		emit_state(sig_id(p), "error", last && *last ? last : "Destination disconnected (code " + std::to_string(code) + ")");
}

struct Handlers {
	const char *sig;
	signal_callback_t cb;
};
const Handlers kHandlers[] = {{"start", on_start}, {"stop", on_stop}, {"reconnect", on_reconnect}, {"reconnect_success", on_reconnect_ok}};

// Caller holds no lock: obs_output_stop / release can fire signals that take g_mu.
void release(obs_output_t *out, obs_service_t *svc, std::string *idp)
{
	if (out) {
		signal_handler_t *sh = obs_output_get_signal_handler(out);
		for (auto &h : kHandlers)
			signal_handler_disconnect(sh, h.sig, h.cb, idp);
		if (obs_output_active(out))
			obs_output_force_stop(out);
		obs_output_release(out);
	}
	if (svc)
		obs_service_release(svc);
	delete idp;
}

struct Live {
	obs_output_t *out;
	obs_service_t *svc;
	std::string *idp;
};
std::vector<Live> g_live; // owned outputs, guarded by g_mu

// Main stream = an active service output that isn't one of ours.
bool main_encoders(obs_encoder_t *&venc, obs_encoder_t *&aenc)
{
	struct Ctx {
		obs_encoder_t *v = nullptr, *a = nullptr;
	} ctx;
	obs_enum_outputs(
		[](void *p, obs_output_t *o) {
			auto *c = static_cast<Ctx *>(p);
			if (!obs_output_active(o) || !(obs_output_get_flags(o) & OBS_OUTPUT_SERVICE))
				return true;
			for (auto &l : g_live)
				if (l.out == o)
					return true;
			c->v = obs_output_get_video_encoder(o);
			c->a = obs_output_get_audio_encoder(o, 0);
			return !(c->v && c->a);
		},
		&ctx);
	venc = ctx.v;
	aenc = ctx.a;
	return venc && aenc;
}

std::vector<Live> take_live()
{
	std::lock_guard lk(g_mu);
	return std::exchange(g_live, {});
}

} // namespace

void outputs_set_emitter(EventEmitter emit)
{
	std::lock_guard lk(g_mu);
	g_emit = std::move(emit);
}

bool outputs_set(obs_data_array_t *targets, std::string &error)
{
	std::lock_guard lk(g_mu);
	if (!g_live.empty()) {
		error = "Stop the extra destinations before changing them.";
		return false;
	}
	std::vector<Target> next;
	size_t n = targets ? obs_data_array_count(targets) : 0;
	for (size_t i = 0; i < n; ++i) {
		obs_data_t *item = obs_data_array_item(targets, i);
		Target t;
		t.id = obs_data_get_string(item, "id");
		t.name = obs_data_get_string(item, "name");
		t.server = obs_data_get_string(item, "server");
		t.key = obs_data_get_string(item, "key");
		obs_data_release(item);
		if (t.id.empty() || t.server.rfind("rtmp", 0) != 0) {
			error = "Each destination needs an id and an rtmp:// or rtmps:// server.";
			return false;
		}
		next.push_back(std::move(t));
	}
	g_targets = std::move(next);
	return true;
}

bool outputs_start(std::string &error)
{
	std::vector<Target> todo;
	obs_encoder_t *venc = nullptr, *aenc = nullptr;
	{
		std::lock_guard lk(g_mu);
		if (!g_live.empty())
			return true; // already running
		if (g_targets.empty())
			return true;
		if (!main_encoders(venc, aenc)) {
			error = "Start the main stream first; extra destinations share its encoders.";
			return false;
		}
		todo = g_targets;
	}

	for (auto &t : todo) {
		obs_data_t *ss = obs_data_create();
		obs_data_set_string(ss, "server", t.server.c_str());
		obs_data_set_string(ss, "key", t.key.c_str());
		std::string base = "aircast-dest-" + t.id;
		obs_service_t *svc = obs_service_create_private("rtmp_custom", base.c_str(), ss);
		obs_data_release(ss);
		obs_output_t *out = obs_output_create("rtmp_output", base.c_str(), nullptr, nullptr);
		auto *idp = new std::string(t.id);
		if (!svc || !out) {
			release(out, svc, idp);
			emit_state(t.id, "error", "Could not create RTMP output.");
			continue;
		}
		obs_output_set_video_encoder(out, venc);
		obs_output_set_audio_encoder(out, aenc, 0);
		obs_output_set_service(out, svc);
		obs_output_set_reconnect_settings(out, 20, 5);
		signal_handler_t *sh = obs_output_get_signal_handler(out);
		for (auto &h : kHandlers)
			signal_handler_connect(sh, h.sig, h.cb, idp);
		{
			std::lock_guard lk(g_mu);
			g_live.push_back({out, svc, idp});
		}
		emit_state(t.id, "connecting", "");
		if (!obs_output_start(out)) {
			const char *err = obs_output_get_last_error(out);
			emit_state(t.id, "error", err && *err ? err : "Could not start destination.");
		}
	}
	return true;
}

void outputs_stop()
{
	for (auto &l : take_live()) {
		std::string id = *l.idp;
		release(l.out, l.svc, l.idp);
		emit_state(id, "idle", "");
	}
}

void outputs_list(obs_data_t *res)
{
	std::lock_guard lk(g_mu);
	obs_data_array_t *arr = obs_data_array_create();
	for (auto &t : g_targets) {
		obs_data_t *d = obs_data_create();
		obs_data_set_string(d, "id", t.id.c_str());
		obs_data_set_string(d, "name", t.name.c_str());
		obs_data_set_string(d, "server", t.server.c_str()); // key never leaves the engine
		obs_data_set_string(d, "state", t.state.c_str());
		obs_data_set_string(d, "error", t.error.c_str());
		obs_data_array_push_back(arr, d);
		obs_data_release(d);
	}
	obs_data_set_array(res, "targets", arr);
	obs_data_array_release(arr);
}

void outputs_shutdown()
{
	outputs_stop();
	std::lock_guard lk(g_mu);
	g_targets.clear();
	g_emit = nullptr;
}

} // namespace aircast
