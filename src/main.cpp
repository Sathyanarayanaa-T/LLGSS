#include <iostream>

extern "C" {
#include <libavcodec/avcodec.h>
#include <opus/opus.h>
}

#include <rtc/rtc.hpp>

int main() {
    rtc::InitLogger(rtc::LogLevel::Warning);
    std::cout << "LLGSS Phase 0 scaffold binary\n"
              << "  libavcodec: " << avcodec_version() << '\n'
              << "  libopus:    " << opus_get_version_string() << '\n'
              << "  status:     ready for Phase 1 core pipeline\n";
    return 0;
}
