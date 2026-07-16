#ifndef XIAOZHI_CAMERA_TOOL_H
#define XIAOZHI_CAMERA_TOOL_H

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

struct CameraPhotoMeta {
    std::string device;
    std::string pixfmt;
    int source_width = 0;
    int source_height = 0;
    int output_width = 0;
    int output_height = 0;
    size_t jpeg_bytes = 0;
};

bool camera_capture_jpeg(std::vector<uint8_t>& jpeg_out,
                         CameraPhotoMeta& meta,
                         std::string& err);

#endif
