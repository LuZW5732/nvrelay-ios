#include "encoder_mf.h"
#include <algorithm>

namespace ts {
namespace {
constexpr uint8_t prefix[]{0,0,0,1};
void Append(Bytes& out, View nal) {
    out.insert(out.end(), std::begin(prefix), std::end(prefix));
    out.insert(out.end(), nal.begin(), nal.end());
}
size_t Start(View data, size_t pos) {
    for (; pos + 2 < data.size(); ++pos)
        if (!data[pos] && !data[pos+1] && data[pos+2] == 1) return pos;
    return data.size();
}
View Take(View& data, unsigned n) {
    if (data.size() < n) throw std::invalid_argument("Truncated NALU length");
    size_t len = 0;
    for (auto c : data.first(n)) len = (len << 8) | c;
    data = data.subspan(n);
    if (!len || len > data.size()) throw std::invalid_argument("Bad NALU length");
    auto nal = data.first(len);
    data = data.subspan(len);
    return nal;
}
} // namespace

void ParameterSets::SequenceHeader(View data) {
    if (data.empty()) return;
    if (data.front() != 1) { Normalize(data); return; }
    // AVCDecoderConfigurationRecord (avcC).
    if (data.size() < 7) throw std::invalid_argument("Truncated avcC");
    lengthBytes_ = (data[4] & 3) + 1;
    unsigned count = data[5] & 31;
    data = data.subspan(6);
    for (unsigned i = 0; i < count; ++i) {
        auto nal = Take(data, 2);
        sps_.assign(nal.begin(), nal.end());
    }
    if (data.empty()) throw std::invalid_argument("Missing avcC PPS count");
    count = data.front();
    data = data.subspan(1);
    for (unsigned i = 0; i < count; ++i) {
        auto nal = Take(data, 2);
        pps_.assign(nal.begin(), nal.end());
    }
}
AccessUnit ParameterSets::Normalize(View data) {
    std::vector<View> nals;
    size_t first = Start(data, 0);
    if (first != data.size() && std::all_of(data.begin(), data.begin()+first,
                                            [](uint8_t x) { return x == 0; })) {
        while (first < data.size()) {
            size_t begin = first + 3;
            first = Start(data, begin);
            size_t end = first;
            while (end > begin && !data[end-1]) --end;
            if (end > begin) nals.push_back(data.subspan(begin, end-begin));
        }
    } else {
        while (!data.empty()) nals.push_back(Take(data, lengthBytes_));
    }
    AccessUnit result;
    for (auto nal : nals) {
        switch (nal.front() & 31) {
        case 5: result.idr = true; break;
        case 7: sps_.assign(nal.begin(), nal.end()); break;
        case 8: pps_.assign(nal.begin(), nal.end()); break;
        }
    }
    // Keep an AUD first, then exactly one ordered pair before any SEI or IDR.
    if (result.idr && (sps_.empty() || pps_.empty()))
        throw std::runtime_error("Encoder returned an IDR without SPS/PPS");
    bool inserted = false;
    for (auto nal : nals) {
        auto type = nal.front() & 31;
        if (result.idr) {
            if (type == 7 || type == 8) continue;
            if (!inserted && type != 9) {
                Append(result.data, sps_);
                Append(result.data, pps_);
                inserted = true;
            }
        }
        Append(result.data, nal);
    }
    return result;
}
} // namespace ts
