// Copyright 2021 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ANDROID_V4L2_CODEC2_COMMON_HEVCNALPARSER_H
#define ANDROID_V4L2_CODEC2_COMMON_HEVCNALPARSER_H

#include <stdint.h>

#include <vector>

#include <v4l2_codec2/common/NalParser.h>

namespace android {

// Helper class to parse HEVC NAL units from data.
class HEVCNalParser : public NalParser {
public:
    // Type of a SPS NAL unit.
    static constexpr uint8_t kIDRType = 19;  //IDR_W_RADL
    static constexpr uint8_t kSPSType = 33;

    HEVCNalParser(const uint8_t* data, size_t length);
    ~HEVCNalParser() = default;

    // Locate the sequence parameter set (SPS).
    bool locateSPS() override;
    bool locateIDR() override;

    // Get the type of the current NAL unit.
    uint8_t type() const override;

    // Find the HEVC video's color aspects in the current SPS NAL.
    bool findCodedColorAspects(ColorAspects* colorAspects) override;

    // HDR metadata carried in prefix SEI messages.
    struct HdrSei {
        // mastering_display_colour_volume (payload type 137), in SEI units:
        // chromaticities in 0.00002, luminances in 0.0001 cd/m2. The three
        // primaries are in bitstream order (normally green, blue, red).
        bool hasMasteringDisplay = false;
        uint16_t primariesX[3] = {};
        uint16_t primariesY[3] = {};
        uint16_t whitePointX = 0;
        uint16_t whitePointY = 0;
        uint32_t maxLuminance = 0;
        uint32_t minLuminance = 0;
        // content_light_level_info (payload type 144), in cd/m2.
        bool hasContentLightLevel = false;
        uint16_t maxContentLightLevel = 0;
        uint16_t maxPicAverageLightLevel = 0;
        // HDR10+ (SMPTE ST 2094-40) user_data_registered_itu_t_t35 (payload
        // type 4): the whole payload, from itu_t_t35_country_code on.
        std::vector<uint8_t> hdr10Plus;
    };

    // Parses the prefix SEI NAL units of an access unit (or of codec config
    // data), stopping at the first slice. Returns true if any HDR metadata
    // was found.
    bool findHdrSei(HdrSei* sei);
};

}  // namespace android

#endif  // ANDROID_V4L2_CODEC2_COMMON_HEVCNALPARSER_H
