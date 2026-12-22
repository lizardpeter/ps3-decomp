#include "vsh_av.h"

#include <cinttypes>
#include <cstdio>
#include <cstring>

namespace {
constexpr uint16_t protocol_version = 0x0205;
constexpr uint32_t reply_bit = UINT32_C(0x80000000);

enum Command : uint32_t {
    av_init = 0x00000001,
    av_fin = 0x00000002,
    av_get_hw_conf = 0x00000003,
    av_get_monitor_info = 0x00000004,
    av_get_ksv_list = 0x00000005,
    av_enable_event = 0x00000006,
    av_disable_event = 0x00000007,
    av_audio_mute = 0x00020002,
    av_hdmi_mode = 0x00040001,
    av_get_cec_config = 0x000a0002,
    video_get_hw_conf = 0x01000006,
    audio_mode = 0x02000002,
    audio_active = 0x02000004,
    audio_inactive = 0x02000005,
    avb_param = 0x04000001,
};

enum Event : uint32_t {
    event_unplugged = 0x10000001,
    event_plugged = 0x10000002,
    event_hdcp_done = 0x10000003,
    event_hdcp_reauth = 0x10000005,
};
constexpr uint32_t bit_unplugged = 1u << 0;
constexpr uint32_t bit_plugged = 1u << 1;
constexpr uint32_t bit_hdcp_done = 1u << 2;
constexpr uint32_t bit_hdcp_reauth = 1u << 4;

enum Status : uint32_t {
    status_success = 0x00,
    status_syscon_fail = 0x02,
    status_invalid_port = 0x04,
    status_unsupported_version = 0x09,
    status_failure = 0x0b,
    status_unsupported_hdmi_mode = 0x12,
};

constexpr uint32_t port_hdmi_0 = 0x00;
constexpr uint32_t port_hdmi_1 = 0x01;
constexpr uint32_t port_avmulti = 0x10;

/* struct ps3av_info_monitor with its full audio and 3D tail. Replies on the
 * HDMI ports, which come from syscon, omit the last word. */
constexpr size_t monitor_info_size = 208;
constexpr size_t hdmi_info_size = monitor_info_size - 4;

/* The TV's HDCP receiver id: 20 set and 20 clear bits, as the format requires. */
constexpr uint8_t receiver_ksv[5] = {0xf0, 0xf0, 0xf0, 0xf0, 0xf0};

uint32_t load(const uint8_t *data, size_t width)
{
    uint32_t value = 0;
    for (size_t i = 0; i < width; ++i)
        value = value << 8 | data[i];
    return value;
}

void store(std::vector<uint8_t> &out, size_t offset, uint32_t value, size_t width)
{
    for (size_t i = 0; i < width; ++i)
        out[offset + i] = static_cast<uint8_t>(value >> (8 * (width - 1 - i)));
}

void append(std::vector<uint8_t> &out, uint32_t value, size_t width)
{
    out.resize(out.size() + width);
    store(out, out.size() - width, value, width);
}

void packet(std::vector<uint8_t> &rx, uint32_t id, const std::vector<uint8_t> &payload)
{
    append(rx, protocol_version, 2);
    append(rx, static_cast<uint32_t>(payload.size() + 4), 2);
    append(rx, id, 4);
    rx.insert(rx.end(), payload.begin(), payload.end());
}

void reply(std::vector<uint8_t> &rx, uint32_t command, uint32_t status,
           const std::vector<uint8_t> &body = {})
{
    std::vector<uint8_t> payload;
    append(payload, status, 4);
    if (status == status_success)
        payload.insert(payload.end(), body.begin(), body.end());
    packet(rx, command | reply_bit, payload);
}

void append_ksv_list(std::vector<uint8_t> &out)
{
    append(out, 1, 4);
    out.insert(out.end(), receiver_ksv, receiver_ksv + sizeof(receiver_ksv));
    out.resize((out.size() + 3) & ~size_t{3});
}
}

bool VshAvManager::set_display(const char *name)
{
    static constexpr struct { const char *name; uint32_t native, supported; } modes[] = {
        {"1080p", 0x4000, 0x400f},
        {"1080i", 0x0008, 0x000f},
        {"720p", 0x0004, 0x0007},
        {"480p", 0x0003, 0x0003},
    };
    for (const auto &mode : modes)
        if (!std::strcmp(name, mode.name)) {
            native_ = mode.native;
            supported_ = mode.supported;
            return true;
        }
    return false;
}

void VshAvManager::hdmi_info(std::vector<uint8_t> &body) const
{
    static constexpr uint8_t id[10] = {0x41, 0xd3, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x24};
    static constexpr char name[] = "PS3 NATIVE TV";
    body.assign(monitor_info_size, 0);
    body[0x00] = port_hdmi_0;
    std::memcpy(&body[0x01], id, sizeof(id));
    body[0x0b] = 1; /* HDMI */
    std::memcpy(&body[0x0c], name, sizeof(name));
    store(body, 0x1c, supported_, 4); /* 60 Hz modes */
    store(body, 0x20, native_, 4);
    store(body, 0x24, supported_, 4); /* 50 Hz modes */
    body[0x3c] = 0x01 | 0x08; /* RGB, selectable quantization range */
    body[0x3d] = 0x01;        /* YUV 4:4:4 */
    body[0x3e] = 0x01;        /* YUV 4:2:2 */
    /* BT.709 primaries and D65 white in 1/1024 units, gamma 2.2 (EDID form). */
    static constexpr uint16_t color[8] = {655, 338, 307, 614, 154, 61, 320, 337};
    for (size_t i = 0; i < 8; ++i)
        store(body, 0x40 + i * 2, color[i], 2);
    store(body, 0x50, 120, 4);
    body[0x54] = 1; /* accepts ACP/ISRC packets */
    body[0x55] = 1; /* front left and right speakers */
    store(body, 0x56, 1, 2);
    body[0x58] = 1;    /* LPCM */
    body[0x59] = 2;    /* channels */
    body[0x5a] = 0x07; /* 32, 44.1, 48 kHz */
    body[0x5b] = 0x07; /* 16, 20, 24 bits */
}

uint32_t VshAvManager::monitor_status(uint32_t avport, std::vector<uint8_t> &body) const
{
    if (avport == port_hdmi_0) {
        hdmi_info(body);
        body.resize(hdmi_info_size);
        return status_success;
    }
    if (avport == port_hdmi_1)
        return status_syscon_fail; /* retail units have one HDMI port */
    if (avport != port_avmulti)
        return status_invalid_port;
    /* Analog ports carry no EDID, so the backend claims every mode. */
    body.assign(monitor_info_size, 0);
    body[0x00] = port_avmulti;
    body[0x0b] = 3;
    store(body, 0x1c, UINT32_MAX, 4);
    store(body, 0x24, UINT32_MAX, 4);
    store(body, 0x34, UINT32_MAX, 4);
    body[0x3c] = body[0x3d] = body[0x3e] = 1;
    body[0x55] = 1;
    store(body, 0x56, 1, 2);
    body[0x58] = 1;
    body[0x59] = 2;
    body[0x5a] = 0x7f;
    body[0x5b] = 0x07;
    return status_success;
}

void VshAvManager::hotplug(std::vector<uint8_t> &rx)
{
    authenticated_ = false;
    if (events_ & bit_unplugged)
        packet(rx, event_unplugged, {});
    if (events_ & bit_plugged) {
        std::vector<uint8_t> info;
        hdmi_info(info);
        info.resize(hdmi_info_size);
        packet(rx, event_plugged, info);
    }
}

void VshAvManager::hdcp_done(std::vector<uint8_t> &rx)
{
    const bool again = authenticated_;
    if (!(events_ & (again ? bit_hdcp_reauth : bit_hdcp_done)))
        return;
    authenticated_ = true;
    std::vector<uint8_t> payload;
    append_ksv_list(payload);
    packet(rx, again ? event_hdcp_reauth : event_hdcp_done, payload);
}

/* A mode set: a list of video, audio, AV-video and AV-audio sub-packets. */
uint32_t VshAvManager::set_av_config(const uint8_t *data, size_t size, bool &hdmi_configured) const
{
    if (size < 16)
        return status_failure;
    size_t offset = 16;
    for (size_t kind = 0; kind < 4; ++kind) {
        for (uint32_t n = load(data + 8 + kind * 2, 2); n; --n) {
            if (size - offset < 8)
                return status_failure;
            const size_t length = load(data + offset + 2, 2) + size_t{4};
            if (length < 8 || length > size - offset)
                return status_failure;
            if (kind == 0 && length >= 36)
                std::printf("AV head %c: mode id %" PRIu32 ", %" PRIu32 "x%" PRIu32 "\n",
                            load(data + offset + 8, 4) ? 'B' : 'A', load(data + offset + 16, 4),
                            load(data + offset + 20, 4), load(data + offset + 24, 4));
            if (kind == 2 && length >= 10 && load(data + offset + 8, 2) == port_hdmi_0)
                hdmi_configured = true;
            offset += length;
        }
    }
    return status_success;
}

/* struct ps3av_pkt_audio_mode. Only linear PCM from the serial port is played. */
void VshAvManager::set_audio_mode(const uint8_t *data, size_t size)
{
    static constexpr uint32_t rates[] = {0, 32000, 44100, 48000, 88200, 96000, 176400, 192000};
    if (size < 40 || data[8] != port_hdmi_0)
        return;
    const uint32_t rate = load(data + 20, 4), bits = load(data + 24, 4);
    if (rate >= 1 && rate <= 7)
        audio_.rate = rates[rate];
    audio_.sample_bytes = bits == 1 ? 2 : 4; /* 16 bits, or 20 and 24 */
    for (uint32_t stream = 0; stream < 4; ++stream)
        if (data[36 + stream]) {
            audio_.stream = stream;
            break;
        }
}

void VshAvManager::send(const uint8_t *data, size_t size, std::vector<uint8_t> &rx)
{
    for (size_t offset = 0; size - offset >= 8;) {
        const uint8_t *in = data + offset;
        const uint32_t command = load(in + 4, 4);
        const size_t length = load(in + 2, 2) + size_t{4};
        if (load(in, 2) != protocol_version) {
            reply(rx, command, status_unsupported_version);
            return;
        }
        if (length < 8 || length > size - offset) {
            reply(rx, command, status_failure);
            return;
        }
        offset += length;
        const uint32_t word = length >= 12 ? load(in + 8, 4) : 0;
        const uint32_t avport = word >> 16;
        std::vector<uint8_t> body;
        switch (command) {
        case av_init:
            events_ |= word & ~reply_bit;
            if (word & reply_bit)
                append(body, 0, 4);
            reply(rx, command, status_success, body);
            break;
        case av_fin:
            events_ = 0;
            reply(rx, command, status_success);
            break;
        case av_enable_event:
        case av_disable_event:
            events_ = command == av_enable_event ? events_ | word : events_ & ~word;
            reply(rx, command, status_success);
            break;
        case av_get_hw_conf:
            append(body, 1, 2); /* HDMI */
            append(body, 1, 2); /* AV Multi */
            append(body, 1, 2); /* S/PDIF */
            append(body, 1, 2); /* extra bitstream support */
            reply(rx, command, status_success, body);
            break;
        case av_get_monitor_info: {
            const uint32_t status = monitor_status(avport, body);
            reply(rx, command, status, body);
            break;
        }
        case av_get_ksv_list:
            if (avport == port_hdmi_0) {
                append(body, avport, 2);
                append(body, 0, 2);
                append_ksv_list(body);
                reply(rx, command, status_success, body);
            } else {
                reply(rx, command, avport == port_hdmi_1 ? status_syscon_fail
                                                         : status_invalid_port);
            }
            break;
        case av_get_cec_config:
        case video_get_hw_conf:
            append(body, 1, 4);
            reply(rx, command, status_success, body);
            break;
        case audio_mode:
            set_audio_mode(in, length);
            reply(rx, command, status_success);
            break;
        case audio_active:
        case audio_inactive:
            if (word & 1) /* HDMI 0 */
                audio_.active = command == audio_active;
            reply(rx, command, status_success);
            break;
        case av_audio_mute:
            if (avport == port_hdmi_0)
                audio_.muted = word & 0xffff;
            reply(rx, command, status_success);
            break;
        case av_hdmi_mode: {
            /* Changing the HDMI mode restarts the link, so the TV replugs. */
            const uint32_t mode = word >> 24;
            if (mode != 0xff && mode & 1) {
                reply(rx, command, status_unsupported_hdmi_mode); /* HDCP off: debug units only */
                break;
            }
            reply(rx, command, status_success);
            hotplug(rx);
            if (configured_)
                hdcp_done(rx);
            break;
        }
        case avb_param: {
            bool hdmi = false;
            const uint32_t status = set_av_config(in, length, hdmi);
            reply(rx, command, status);
            if (status == status_success) {
                configured_ = hdmi;
                if (hdmi)
                    hdcp_done(rx);
            }
            break;
        }
        default:
            reply(rx, command, status_success);
            break;
        }
    }
}
