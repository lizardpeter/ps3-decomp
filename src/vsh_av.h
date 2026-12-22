#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "vsh_audio.h"

/*
 * AV manager behind sys_uart (LV2 367-370): answers the libavset command
 * stream the way a retail console with one HDMI TV attached does. Packet
 * layouts follow Linux's asm/ps3av.h.
 */
class VshAvManager {
public:
    /* Best mode of the attached TV: "1080p" (default), "1080i", "720p", or
     * "480p". Returns false and changes nothing for any other name. */
    bool set_display(const char *name);

    /* Parse one sys_uart_send buffer, appending replies and events to rx. */
    void send(const uint8_t *data, size_t size, std::vector<uint8_t> &rx);

    /* The sound on HDMI. */
    const AudioMode &audio() const { return audio_; }

private:
    void set_audio_mode(const uint8_t *packet, size_t size);
    uint32_t monitor_status(uint32_t avport, std::vector<uint8_t> &body) const;
    void hdmi_info(std::vector<uint8_t> &body) const;
    uint32_t set_av_config(const uint8_t *packet, size_t size, bool &hdmi_configured) const;
    void hotplug(std::vector<uint8_t> &rx);
    void hdcp_done(std::vector<uint8_t> &rx);

    uint32_t native_{0x4000};
    uint32_t supported_{0x400f};
    uint32_t events_{};
    bool authenticated_{};
    bool configured_{};
    AudioMode audio_{};
};
