#include <gtest/gtest.h>

#include <dirent.h>
#include <unistd.h>

#include <cstdlib>
#include <string>

#include "platform/linux/pipewire_audio_capture.hpp"
#include "platform/linux/pipewire_video_capture.hpp"
#include "platform/linux/raii_fd.hpp"
#include "platform/linux/xdg_portal_session.hpp"

namespace {

using namespace llgss::platform::linux_cap;

int CountOpenFds() {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    while (::readdir(dir) != nullptr) {
        ++count;
    }
    ::closedir(dir);
    return count;
}

TEST(LinuxCaptureRaiiTest, UniqueFdMoveDupReleaseAndZeroLeaks) {
    const int baseline = CountOpenFds();
    ASSERT_GT(baseline, 0);

    for (int i = 0; i < 64; ++i) {
        int pipe_fds[2] = {-1, -1};
        ASSERT_EQ(::pipe(pipe_fds), 0);
        UniqueFd r(pipe_fds[0]);
        UniqueFd w(pipe_fds[1]);
        EXPECT_TRUE(r.valid());
        EXPECT_TRUE(w.valid());

        UniqueFd dup_r = r.Dup();
        EXPECT_TRUE(dup_r.valid());
        EXPECT_NE(dup_r.get(), r.get());

        UniqueFd moved = std::move(dup_r);
        EXPECT_FALSE(dup_r.valid());
        EXPECT_TRUE(moved.valid());

        const int raw = moved.Release();
        EXPECT_FALSE(moved.valid());
        ASSERT_GE(raw, 0);
        ::close(raw);
    }

    EXPECT_EQ(CountOpenFds(), baseline);
}

TEST(LinuxCaptureRaiiTest, UninitializedCapturesStopSafelyAndAcquireReturnsFalse) {
    PipeWireVideoCapture video;
    video.Stop();
    video.Stop();
    llgss::core::GpuFrame vframe;
    EXPECT_FALSE(video.AcquireFrame(vframe, 10));
    EXPECT_TRUE(video.NotifyDmaBufEncoderFailure(0x0ULL, "unsupported"));
    EXPECT_EQ(video.FallbackSnapshot().mode, CaptureMemoryMode::kShm);

    PipeWireAudioCapture audio;
    audio.Stop();
    audio.Stop();
    llgss::core::AudioFrame aframe;
    EXPECT_FALSE(audio.AcquireFrame(aframe, 10));

    XdgPortalSession portal;
    portal.Stop();
    portal.Stop();
    EXPECT_FALSE(portal.is_open());
}

TEST(LinuxCaptureRaiiTest, PortalOpenFailsGracefullyWithoutSessionBus) {
    const char* old_bus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    std::string saved = old_bus != nullptr ? old_bus : "";
    const bool had_bus = old_bus != nullptr;

    ::setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/llgss-no-bus", 1);

    XdgPortalSession portal;
    PortalSessionOptions opts;
    opts.response_timeout_ms = 200;
    PortalStreamInfo info;
    EXPECT_FALSE(portal.Open(opts, info));
    EXPECT_FALSE(portal.last_error().empty());
    EXPECT_FALSE(info.pipewire_fd.valid());

    if (had_bus) {
        ::setenv("DBUS_SESSION_BUS_ADDRESS", saved.c_str(), 1);
    } else {
        ::unsetenv("DBUS_SESSION_BUS_ADDRESS");
    }
}

} // namespace
