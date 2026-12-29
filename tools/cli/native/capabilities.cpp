#include "catalog.hpp"
extern "C" {
#include "n2t_video.h"
}
#include <iomanip>
#include <memory>

namespace cli
{
static string dmabuf(string id, string role, const J &cfg)
{
    try {
        Fd fd;
        auto row = checked_plugin(id, role, fd, cfg);
        Process probe({str(row["path"]), "--probe-dmabuf"});
        probe.executable = fd;
        return trim(probe.capture("", 3));
    } catch (const exception &) {
        // Missing plugins and older builds cannot confirm support.
        return "";
    }
}

static bool video(bool encode)
{
#ifdef __linux__
    // Independent black IDR (libx264, 128x96) also tests decode on decoder-only hosts.
    static const unsigned char idr[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x0a, 0xda, 0x08, 0x36, 0xc0,
        0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c,
        0x48, 0x9a, 0x80, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8, 0x00,
        0x00, 0x01, 0x65, 0x88, 0x84, 0x3a, 0x26, 0x28, 0x00, 0x09, 0x02, 0xc9,
        0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xc9, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
        0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
        0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75, 0xd7, 0x5d, 0x75,
        0xe0
    };
    std::unique_ptr<n2t_video, decltype(&n2t_video_stop)> codec(n2t_video_start(), n2t_video_stop);
    auto v = codec.get();
    if (!v)
        return false;
    unsigned char pixels[128 * 96 * 4];
    if (encode)
        memset(pixels, 255, sizeof pixels);
    int rc = encode ? n2t_video_encode(v, 128, 96, N2T_PIXEL_FORMAT_RGBA8, pixels, sizeof pixels)
                    : n2t_video_decode(v, 128, 96, N2T_PIXEL_FORMAT_RGBA8, idr, sizeof idr);
    if (rc)
        return false;
    const void *data;
    size_t bytes;
    while (!(rc = n2t_video_finish(v, &data, &bytes)))
        readable(n2t_video_fd(v), 100);
    return rc == 1 && (encode ? bytes && n2t_video_is_idr(v) : bytes == sizeof pixels);
#else
    (void)encode;
    return false;
#endif
}

J capabilities()
{
    J wire = obj();
#define CAP(name) wire[#name] = true;
    N2T_FOR_EACH_CAP(CAP)
#undef CAP
    string wl;
    bool viewer = false;
    try {
        auto cfg = defaults();
        wl = dmabuf("wl", "app", cfg);
        viewer = dmabuf("sdl", "viewer", cfg) == "import";
    } catch (const exception &) {
        // Video support is independent of plugin configuration.
    }
    auto runtime = obj({{"egl_dmabuf_import", viewer},
                        {"wl_dmabuf", wl == "import" || wl == "export"},
                        {"wl_dmabuf_export", wl == "export"},
                        {"gpu_link", viewer && wl == "export" && env("N2T_GPU_LINK", "1") == "1"},
                        {"h264_encode", video(true)},
                        {"h264_decode", video(false)}});
    return obj({{"protocol", to_string(N2T_VERSION_MAJOR) + "." + to_string(N2T_VERSION_MINOR)},
                {"wire", wire}, {"runtime", runtime}});
}

int show_capabilities(const string &host, bool json)
{
    auto local = capabilities();
    J remote, available;
    if (!host.empty()) {
        remote = request(host, "capabilities", obj());
        auto protocol = str(remote["protocol"]);
        auto dot = protocol.find('.');
        if (!dot || dot == string::npos || dot + 1 == protocol.size() || protocol.rfind('.') != dot ||
            protocol.find_first_not_of("0123456789.") != string::npos ||
            !remote["wire"].isObject() || !remote["runtime"].isObject())
            throw runtime_error("invalid capabilities response");
        for (auto section : {"wire", "runtime"})
            for (const auto &value : remote[section])
                if (!value.isBool())
                    throw runtime_error("invalid capabilities response");
        bool compatible = protocol.substr(0, dot) == to_string(N2T_VERSION_MAJOR);
        for (auto &name : local["wire"].getMemberNames())
            available[name] = compatible && remote["wire"].get(name, false) == true;
        for (auto name : {"SHM", "SHM_REPLAY", "GPU_LINK", "GPU_REPAIR"})
            available[name] = false;
        available["H264"] = available["H264"] == true && remote["runtime"].get("h264_encode", false) == true &&
                            local["runtime"]["h264_decode"] == true;
    }
    if (json) {
        std::cout << dump(host.empty() ? local : obj({{"host", host}, {"local", local},
                                                      {"remote", remote}, {"available", available}}))
                  << "\n";
        return 0;
    }
    auto cell = [](const J &v) { return v == true ? "yes" : "no"; };
    std::cout << std::left << std::setw(22) << "Protocol" << std::setw(10) << str(local["protocol"]);
    if (!host.empty())
        std::cout << str(remote["protocol"]) << " (" << host << ")";
    std::cout << "\n";
    for (auto section : {"wire", "runtime"}) {
        std::cout << std::setw(22) << section << std::setw(10) << "local";
        if (!host.empty())
            std::cout << std::setw(10) << "remote" << (string(section) == "wire" ? "SSH" : "");
        std::cout << "\n";
        for (auto &name : local[section].getMemberNames()) {
            std::cout << std::setw(22) << name << std::setw(10) << cell(local[section][name]);
            if (!host.empty()) {
                std::cout << std::setw(10) << cell(remote[section][name]);
                if (available.isMember(name))
                    std::cout << cell(available[name]);
            }
            std::cout << "\n";
        }
    }
    return 0;
}
} // namespace cli
