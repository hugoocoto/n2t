#include "common.hpp"
#include <lz4.h>
#include <zlib.h>
#include <zstd.h>
namespace
{
string transform_block(string codec, bool encode, const string &data, size_t capacity)
{
    string out(capacity, 0);
    size_t n;
    if (codec == "gzip-1") {
        z_stream z{};
        int status = encode ? deflateInit2(&z, 1, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY)
                            : inflateInit2(&z, 31);
        require(status == Z_OK, "gzip init failed");
        z.next_in = (Bytef *)data.data();
        z.avail_in = data.size();
        z.next_out = (Bytef *)out.data();
        z.avail_out = capacity;
        status = encode ? deflate(&z, Z_FINISH) : inflate(&z, Z_FINISH);
        n = z.total_out;
        if (encode)
            deflateEnd(&z);
        else
            inflateEnd(&z);
        require(status == Z_STREAM_END, "gzip failed");
    } else if (codec == "Zstd-1")
        n = encode ? ZSTD_compress(out.data(), capacity, data.data(), data.size(), 1)
                   : ZSTD_decompress(out.data(), capacity, data.data(), data.size());
    else
        n = encode ? LZ4_compress_default(data.data(), out.data(), data.size(), capacity)
                   : LZ4_decompress_safe(data.data(), out.data(), data.size(), capacity);
    require(n && n <= capacity, codec + " failed");
    out.resize(n);
    return out;
}
double cpu_us()
{
    timespec ts{};
    checked(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts));
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1000.;
}
pair<string, double> measure(const string &data, string codec, bool encode, size_t capacity)
{
    auto run = [&] { return transform_block(codec, encode, data, capacity); };
    auto result = run();
    int count = clamp<int>(262144 / data.size(), 1, 256);
    vector<double> samples;
    for (int i = 0; i < 9; i++) {
        double start = cpu_us();
        for (int j = 0; j < count; j++)
            run();
        samples.push_back((cpu_us() - start) / count);
    }
    return {move(result), median(samples)};
}
J compare(const string &data)
{
    J rows = arr();
    size_t n = data.size();
    require(n && n < LZ4_MAX_INPUT_SIZE, "invalid codec fixture size");
    for (string codec : {"raw", "gzip-1", "Zstd-1", "LZ4"}) {
        double enc = 0, dec = 0;
        size_t len = n;
        if (codec != "raw") {
            auto a = measure(data, codec, true, n + n / 128 + 128);
            auto b = measure(a.first, codec, false, n);
            require(b.first == data, codec + " round trip failed");
            len = a.first.size();
            enc = a.second;
            dec = b.second;
        }
        J row = obj({{"codec", codec},
                     {"bytes", Num(len)},
                     {"encode_us", nearbyint(enc * 1000) / 1000},
                     {"decode_us", nearbyint(dec * 1000) / 1000}});
        for (int rate : {10, 100})
            row["ms_" + to_string(rate)] = nearbyint((enc + dec + 8. * len / rate) * 1000) / 1e6;
        rows.append(row);
    }
    return obj({{"sha256", sha(data)}, {"rows", rows}});
}
} // namespace
int codec_main(int argc, char **argv)
{
    Args args(argc, argv, "", "", "");
    valid(args.pos.empty(), "no arguments expected");
    auto paper = (root / "docs/paper/n2t-paper").string();
    Temp tmp;
    auto ppm = command({"pdftoppm", "-singlefile", "-scale-to", "1024", paper + ".pdf"});
    save(tmp.path / "input.ppm", ppm);
    auto rgba = command({"convert", tmp.path / "input.ppm", "-depth", "8", "rgba:-"});
    cout << json(obj({{"Text", compare(file(paper + ".typ"))},
                      {"PDF", compare(file(paper + ".pdf"))},
                      {"RGBA", compare(rgba)},
                      {"Tiny", compare("hello n2t\n")}}));
    return 0;
}
