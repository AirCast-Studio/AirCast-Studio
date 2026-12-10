// Localhost binary WebSocket server for low-latency live video preview in AirCast Studio Desktop.
// Streams tightly packed I420 frames for each connected camera (channel_id = camera_id > 0) and
// the composed OBS program output (channel_id = 0) to 127.0.0.1 — replacing base64 JPEG snapshots.
#pragma once
#include <cstdint>
#include <string>

struct AVFrame;

namespace aircast {

struct PreviewEndpoint {
	uint16_t port = 0;
	std::string token;
};

struct ProgramPreviewState {
	bool enabled = false;
	uint32_t width = 0;
	uint32_t height = 0;
};

PreviewEndpoint start_preview_server();
void stop_preview_server();

// Attach/detach the OBS raw video callback for Program output (channel 0).
// Detached automatically before SetVideoSettings (canvas resize) or on shutdown.
ProgramPreviewState set_program_preview(bool enabled);

// Mark which camera_id is currently shown in the main Preview monitor (0 = none).
// Selected camera streams at up to 960 px @ full fps; other cards are capped at 320 px @ 10 fps.
void set_selected_preview_camera(int camera_id);

// Non-blocking: copies/downsamples an I420/NV12 AVFrame into the latest-frame mailbox for `camera_id`
// (or `camera_id | 0x80000000` when `face` is true for the game-mode face feed).
// No-op when no preview client is connected.
void push_camera_preview(int camera_id, const AVFrame *fr, bool face = false);

} // namespace aircast
