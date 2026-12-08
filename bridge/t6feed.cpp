// t6feed: the Tracker 6 as greyscale frames in /dev/shm, for the
// MediaCaptureClientLib stand-in under Wine.
//
//   t6feed [--exposure auto|N] [--gain N] [--verbose]
//
// Streams MJPEG 960x536 at 120 fps over V4L2, decodes each frame to 8-bit
// grey (TurboJPEG), turns it to the roll Game Hub set (see ApplyRoll), and
// publishes it in the shared ring described in feed.h.
// Camera controls it changes are put back on exit (Ctrl+C / SIGTERM), and the
// shared file is removed so the stand-in sees the camera go.
#include "feed.h"


#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

// TurboJPEG, loaded at run time: libturbojpeg.so.0 has the same name and API on
// every major distro, unlike libjpeg (libjpeg.so.62 vs .8).
struct TurboJpeg {
    void* lib = nullptr;
    void* handle = nullptr;
    void* (*init)() = nullptr;
    int (*decompress)(void*, const unsigned char*, unsigned long, unsigned char*, int, int, int, int, int) = nullptr;
    char* (*error)(void*) = nullptr;
    bool Load() {
        if (!(lib = dlopen("libturbojpeg.so.0", RTLD_NOW))) return false;
        init = reinterpret_cast<void* (*)()>(dlsym(lib, "tjInitDecompress"));
        decompress = reinterpret_cast<int (*)(void*, const unsigned char*, unsigned long, unsigned char*, int, int, int,
                                              int, int)>(dlsym(lib, "tjDecompress2"));
        error = reinterpret_cast<char* (*)(void*)>(dlsym(lib, "tjGetErrorStr2"));
        return init && decompress && (handle = init());
    }
    // Decode one MJPEG frame to 8-bit grey (TJPF_GRAY = 6).
    bool Grey(const void* jpeg, size_t size, uint8_t* out, int w, int h, int pitch) {
        return decompress(handle, static_cast<const unsigned char*>(jpeg), size, out, w, pitch, h, 6, 0) == 0;
    }
};

std::atomic<bool> g_stop{false};
void OnSignal(int) { g_stop = true; }

std::string ReadLine(const std::string& path) {
    std::string s;
    if (FILE* f = std::fopen(path.c_str(), "r")) {
        char b[128];
        if (std::fgets(b, sizeof b, f)) s = b;
        std::fclose(f);
    }
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

// The Tracker 6's capture node: index 0 of the video4linux devices whose USB
// parent is 2104:0410.
std::string FindCamera() {
    DIR* d = opendir("/sys/class/video4linux");
    if (!d) return {};
    std::string found;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.rfind("video", 0) != 0) continue;
        std::string base = "/sys/class/video4linux/" + n;
        if (ReadLine(base + "/index") != "0") continue;
        // device -> the USB interface; its parent holds idVendor/idProduct.
        if (ReadLine(base + "/device/../idVendor") == "2104" &&
            ReadLine(base + "/device/../idProduct") == "0410") {
            found = "/dev/" + n;
            break;
        }
    }
    closedir(d);
    return found;
}

int Ioctl(int fd, unsigned long req, void* arg) {
    int r;
    do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}

uint64_t NowUs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

struct Restorer {
    int fd = -1;
    std::vector<std::pair<uint32_t, int32_t>> saved;
    bool Set(uint32_t id, int32_t v) {
        v4l2_control c{id, 0};
        if (Ioctl(fd, VIDIOC_G_CTRL, &c) < 0) return false;
        const int32_t before = c.value;
        c.value = v;
        if (Ioctl(fd, VIDIOC_S_CTRL, &c) < 0) return false;
        saved.push_back({id, before});
        return true;
    }
    void Restore() {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            v4l2_control c{it->first, it->second};
            Ioctl(fd, VIDIOC_S_CTRL, &c);
        }
        saved.clear();
    }
};

// Roll is the Tracker 6's mount-orientation control. On Windows, Game Hub
// writes it to the camera and the camera turns its own picture. We never write
// it (that needs root), so the camera stays at 2, upright, and the feed makes
// the other views in software. Bit 0 set = left-right mirror; bit 1 clear =
// top-bottom flip; 1 (both) = turned 180 degrees, for a bottom-mounted tracker.
const char* RollName(uint32_t roll) {
    switch (roll) {
    case 2: return "upright, top mount";
    case 1: return "turned 180 degrees, bottom mount";
    case 3: return "mirrored left-right";
    case 0: return "flipped top-bottom";
    default: return "unknown; ignored";
    }
}

void ApplyRoll(uint8_t* img, uint32_t roll) {
    if (roll > 3 || roll == 2) return;
    if (roll & 1)  // mirror each row
        for (int y = 0; y < T6FEED_HEIGHT; ++y) {
            uint8_t* row = img + (size_t)y * T6FEED_STRIDE;
            std::reverse(row, row + T6FEED_WIDTH);
        }
    if (!(roll & 2))  // flip the rows
        for (int y = 0; y < T6FEED_HEIGHT / 2; ++y)
            std::swap_ranges(img + (size_t)y * T6FEED_STRIDE, img + (size_t)y * T6FEED_STRIDE + T6FEED_WIDTH,
                             img + (size_t)(T6FEED_HEIGHT - 1 - y) * T6FEED_STRIDE);
}

}  // namespace

int main(int argc, char** argv) {
    int exposure = -1;  // -1 = auto exposure (as Windows leaves it)
    int gain = -1;      // -1 = leave as it is
    bool verbose = false;
    int watch_consumer = 0;  // seconds without a consumer heartbeat before exiting; 0 = never
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--exposure" && i + 1 < argc) {
            std::string v = argv[++i];
            exposure = v == "auto" ? -1 : std::atoi(v.c_str());
        } else if (a == "--gain" && i + 1 < argc) gain = std::atoi(argv[++i]);
        else if (a == "--verbose") verbose = true;
        else if (a == "--watch-consumer" && i + 1 < argc) watch_consumer = std::atoi(argv[++i]);
        else if (a == "--log" && i + 1 < argc) {
            if (!std::freopen(argv[++i], "a", stderr)) return 2;
            setvbuf(stderr, nullptr, _IOLBF, 0);
        } else {
            std::fprintf(stderr, "usage: t6feed [--exposure auto|N (100 us units)] [--gain 0-63] [--verbose]\n"
                                 "              [--watch-consumer SECONDS] [--log FILE]\n");
            return 2;
        }
    }

    // One feed at a time: a second start (e.g. Game Hub restarted) just leaves.
    const int lock = open(T6FEED_LOCK_LINUX, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0) {
        std::fprintf(stderr, "t6feed: already running\n");
        return 0;
    }
    TurboJpeg tj;
    if (!tj.Load()) {
        std::fprintf(stderr, "t6feed: libturbojpeg.so.0 not found; install your distribution's TurboJPEG package "
                             "(Fedora: turbojpeg, Debian/Ubuntu: libturbojpeg0, Arch: libjpeg-turbo)\n");
        return 1;
    }
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    const std::string node = FindCamera();
    if (node.empty()) { std::fprintf(stderr, "t6feed: no Tracker 6 (2104:0410) found\n"); return 1; }
    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) { std::fprintf(stderr, "t6feed: %s: %s\n", node.c_str(), strerror(errno)); return 1; }

    Restorer restore;
    restore.fd = fd;
    // Auto exposure as Windows runs it, but never let the camera slow below
    // 120 fps in dim light (that is what "dynamic framerate" would do).
    if (exposure < 0) restore.Set(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_APERTURE_PRIORITY);
    else {
        restore.Set(V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
        restore.Set(V4L2_CID_EXPOSURE_ABSOLUTE, exposure);
    }
    restore.Set(V4L2_CID_EXPOSURE_AUTO_PRIORITY, 0);
    if (gain >= 0) restore.Set(V4L2_CID_GAIN, gain);

    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = T6FEED_WIDTH;
    fmt.fmt.pix.height = T6FEED_HEIGHT;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    if (Ioctl(fd, VIDIOC_S_FMT, &fmt) < 0 || fmt.fmt.pix.width != T6FEED_WIDTH ||
        fmt.fmt.pix.height != T6FEED_HEIGHT) {
        std::fprintf(stderr, "t6feed: cannot set MJPEG %dx%d\n", T6FEED_WIDTH, T6FEED_HEIGHT);
        restore.Restore();
        return 1;
    }
    v4l2_streamparm parm{};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe = {1, 120};
    Ioctl(fd, VIDIOC_S_PARM, &parm);

    v4l2_requestbuffers req{};
    req.count = 6;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (Ioctl(fd, VIDIOC_REQBUFS, &req) < 0) { std::perror("t6feed: REQBUFS"); restore.Restore(); return 1; }
    std::vector<std::pair<void*, size_t>> bufs(req.count);
    for (unsigned i = 0; i < req.count; ++i) {
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        Ioctl(fd, VIDIOC_QUERYBUF, &b);
        bufs[i] = {mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset), b.length};
        Ioctl(fd, VIDIOC_QBUF, &b);
    }

    // The shared ring.
    const int shm = open(T6FEED_PATH_LINUX, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (shm < 0 || ftruncate(shm, T6FEED_FILE_BYTES) < 0) { std::perror("t6feed: " T6FEED_PATH_LINUX); restore.Restore(); return 1; }
    void* base = mmap(nullptr, T6FEED_FILE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    auto* h = static_cast<t6feed_header*>(base);
    std::memset(h, 0, sizeof(*h));
    h->version = T6FEED_VERSION;
    h->width = T6FEED_WIDTH;
    h->height = T6FEED_HEIGHT;
    h->stride = T6FEED_STRIDE;
    h->slots = T6FEED_SLOTS;
    h->slot_bytes = T6FEED_SLOT_BYTES;
    h->helper_pid = (uint32_t)getpid();
    // Game Hub sets roll only when it opens the camera, so a feed started in
    // the middle of a session (the stand-in replacing a stalled one) takes the
    // last roll from the lock file, where every feed keeps it.
    uint32_t saved_roll = 0;
    if (pread(lock, &saved_roll, sizeof saved_roll, 0) == sizeof saved_roll && saved_roll >= 1 && saved_roll <= 4)
        h->roll_request = saved_roll;
    __atomic_store_n(&h->magic, T6FEED_MAGIC, __ATOMIC_RELEASE);

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (Ioctl(fd, VIDIOC_STREAMON, &type) < 0) { std::perror("t6feed: STREAMON"); restore.Restore(); unlink(T6FEED_PATH_LINUX); return 1; }
    std::fprintf(stderr, "t6feed: %s streaming 960x536 MJPEG at 120 fps into %s (exposure %s); Ctrl+C to stop\n",
                 node.c_str(), T6FEED_PATH_LINUX, exposure < 0 ? "auto" : std::to_string(exposure).c_str());

    uint64_t n = 0, bad = 0, last_report = NowUs(), frames_at_report = 0;
    // Consumer watchdog: started by the stand-in, the feed outlives Wine, so it
    // stops when the stand-in's heartbeat has been still for watch_consumer s.
    uint32_t seen_beat = 0;
    uint64_t beat_changed_us = NowUs();
    uint32_t last_roll = 0;
    while (!g_stop) {
        if (watch_consumer > 0) {
            const uint32_t beat = __atomic_load_n(&h->consumer_beat, __ATOMIC_ACQUIRE);
            const uint64_t now = NowUs();
            if (beat != seen_beat) { seen_beat = beat; beat_changed_us = now; }
            else if (now - beat_changed_us > (uint64_t)watch_consumer * 1000000) {
                std::fprintf(stderr, "t6feed: no consumer for %d s, stopping\n", watch_consumer);
                break;
            }
        }
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 1000) <= 0) continue;
        v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        if (Ioctl(fd, VIDIOC_DQBUF, &b) < 0) { if (errno == ENODEV) break; continue; }
        const uint64_t ts = (uint64_t)b.timestamp.tv_sec * 1000000 + b.timestamp.tv_usec;
        // Game Hub's roll (mount orientation) request, via t6camctl.
        if (const uint32_t r = __atomic_load_n(&h->roll_request, __ATOMIC_ACQUIRE); r != last_roll) {
            last_roll = r;
            if (r) {
                std::fprintf(stderr, "t6feed: roll %u (%s)%s\n", r - 1, RollName(r - 1),
                             r == saved_roll ? ", kept from the last feed" : ", set by Game Hub");
                if (pwrite(lock, &r, sizeof r, 0) != sizeof r) std::perror("t6feed: saving roll");
                saved_roll = r;
            }
        }
        if (!(b.flags & V4L2_BUF_FLAG_ERROR) && b.bytesused > 0) {
            const uint64_t next = n + 1;
            const unsigned s = next % T6FEED_SLOTS;
            __atomic_store_n(&h->slot[s].seq, 0, __ATOMIC_RELEASE);
            if (tj.Grey(bufs[b.index].first, b.bytesused, t6feed_pixels(base, s), T6FEED_WIDTH, T6FEED_HEIGHT,
                        T6FEED_STRIDE)) {
                if (last_roll) ApplyRoll(t6feed_pixels(base, s), last_roll - 1);
                h->slot[s].timestamp_us = ts;
                __atomic_store_n(&h->slot[s].seq, next, __ATOMIC_RELEASE);
                __atomic_store_n(&h->latest, next, __ATOMIC_RELEASE);
                __atomic_store_n(&h->heartbeat_us, NowUs(), __ATOMIC_RELEASE);
                n = next;
            } else {
                ++bad;
            }
        } else {
            ++bad;
        }
        Ioctl(fd, VIDIOC_QBUF, &b);
        const uint64_t now = NowUs();
        if (verbose && now - last_report >= 5000000) {
            std::fprintf(stderr, "t6feed: %.1f fps, %llu frames, %llu damaged\n",
                         (n - frames_at_report) * 1e6 / (double)(now - last_report),
                         (unsigned long long)n, (unsigned long long)bad);
            last_report = now;
            frames_at_report = n;
        }
    }

    Ioctl(fd, VIDIOC_STREAMOFF, &type);
    __atomic_store_n(&h->magic, 0, __ATOMIC_RELEASE);
    munmap(base, T6FEED_FILE_BYTES);
    close(shm);
    unlink(T6FEED_PATH_LINUX);
    for (auto& [p, len] : bufs) munmap(p, len);
    restore.Restore();
    close(fd);
    std::fprintf(stderr, "t6feed: stopped after %llu frames (%llu damaged); camera settings restored\n",
                 (unsigned long long)n, (unsigned long long)bad);
    return 0;
}
