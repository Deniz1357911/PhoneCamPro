#pragma once

#include <cstdint>

namespace phonecam {

// Network ports
constexpr uint16_t DEFAULT_STREAM_PORT    = 55555;
constexpr uint16_t DEFAULT_DISCOVERY_PORT = 55556;

// Magic numbers (little-endian on wire)
constexpr uint32_t PACKET_MAGIC = 0x5043414D; // "PCAM"
constexpr uint32_t PROTOCOL_VERSION = 1;

// Codec identifiers
enum CodecType : uint8_t {
    CODEC_H264 = 1,
    CODEC_HEVC = 2,
};

// Camera lens facing / selection
enum LensFacing : uint8_t {
    LENS_BACK_MAIN  = 0,
    LENS_FRONT      = 1,
    LENS_BACK_WIDE  = 2,
    LENS_BACK_TELE  = 3,
};

// Packet types (bidirectional over single low-latency TCP connection)
enum PacketType : uint8_t {
    PKT_HELLO        = 1, // Phone -> PC: device capabilities & active stream config
    PKT_VIDEO_FRAME  = 2, // Phone -> PC: Annex-B H.264/HEVC access unit (SPS/PPS prepended on IDR)
    PKT_SET_CONFIG   = 3, // PC -> Phone: change resolution, fps, codec, bitrate, lens
    PKT_REQUEST_IDR  = 4, // PC -> Phone: immediately generate keyframe
    PKT_CAMERA_CTRL  = 5, // PC -> Phone: zoom, exposure, focus, torch, rotation
    PKT_PING         = 6, // Heartbeat / RTT measurement
    PKT_PONG         = 7,
    PKT_ORIENTATION  = 8, // Phone -> PC: live rotationDeg (uint16_t: 0, 90, 180, 270) without restarting encoder
};

// Frame flags
enum FrameFlags : uint16_t {
    FRAME_FLAG_KEYFRAME = 1 << 0,
    FRAME_FLAG_CONFIG   = 1 << 1, // Contains SPS/PPS/VPS
};

#pragma pack(push, 1)

struct PacketHeader {
    uint32_t magic;        // PACKET_MAGIC
    uint8_t  type;         // PacketType
    uint8_t  codec;        // CodecType (for video/config)
    uint16_t flags;        // FrameFlags
    uint32_t payloadSize;  // Byte length following this header
    int64_t  timestampUs;  // Monotonic capture timestamp in microseconds
};

struct StreamConfigPayload {
    uint16_t width;        // e.g. 1920, 3840, 1280
    uint16_t height;       // e.g. 1080, 2160, 720
    uint16_t fps;          // e.g. 120, 60, 30
    uint8_t  codec;        // CODEC_H264 or CODEC_HEVC
    uint8_t  lens;         // LensFacing
    uint32_t bitrateKbps;  // e.g. 25000 (25 Mbps) for 1080p120 or 35000 for 4K30
    uint16_t rotationDeg;  // 0, 90, 180, 270
    uint16_t reserved;
};

struct CameraControlPayload {
    float    zoomRatio;    // 1.0 .. maxZoom
    int16_t  exposureComp; // EV steps (-12 .. +12)
    uint8_t  torchOn;      // 0 or 1
    uint8_t  autoFocus;    // 1 = continuous AF, 0 = lock
    float    focusDistance;// diopters when autoFocus == 0
};

struct HelloPayload {
    uint32_t protocolVersion;
    StreamConfigPayload activeConfig;
    uint32_t capabilities; // bitmask: 1=1080p120, 2=4K30, 4=HEVC
    char     deviceName[64];
};

#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 20, "PacketHeader must be 20 bytes");
static_assert(sizeof(StreamConfigPayload) == 16, "StreamConfigPayload must be 16 bytes");

} // namespace phonecam
