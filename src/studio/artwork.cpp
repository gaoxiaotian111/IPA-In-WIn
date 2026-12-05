#include "library.h"
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <miniz.h>

QImage readIconImage(const QByteArray &data) {
    if (data.mid(12, 4) != "CgBI")
        return QImage::fromData(data);
    // Apple's optimized PNG stores filtered, premultiplied BGR(A) scanlines
    // in a raw DEFLATE stream. Keep the IPA bytes untouched.
    int w = 0, h = 0, channels = 0;
    QByteArray compressed;
    for (qsizetype pos = 8; pos + 12 <= data.size();) {
        const quint32 len = qFromBigEndian<quint32>(data.constData() + pos);
        if (len > data.size() - pos - 12)
            return {};
        const auto tag = data.mid(pos + 4, 4);
        const auto *chunk = reinterpret_cast<const uchar *>(data.constData() + pos + 8);
        if (tag == "IHDR") {
            if (len != 13 || chunk[8] != 8 || chunk[10] || chunk[11] || chunk[12])
                return {};
            const auto width = qFromBigEndian<quint32>(chunk), height = qFromBigEndian<quint32>(chunk + 4);
            if (!width || width > 2048 || !height || height > 2048)
                return {};
            w = int(width);
            h = int(height);
            channels = chunk[9] == 6 ? 4 : chunk[9] == 2 ? 3 : 0;
        } else if (tag == "IDAT")
            compressed.append(reinterpret_cast<const char *>(chunk), len);
        pos += len + 12;
    }
    if (!w || !h || !channels || compressed.isEmpty())
        return {};
    const int stride = w * channels + 1;
    QByteArray raw(stride * h, Qt::Uninitialized);
    if (tinfl_decompress_mem_to_mem(raw.data(), raw.size(), compressed.constData(), compressed.size(), 0) !=
        size_t(raw.size()))
        return {};
    QImage image(w, h, QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < h; ++y) {
        auto *row = reinterpret_cast<uchar *>(raw.data()) + y * stride + 1;
        const int filter = row[-1];
        if (filter > 4)
            return {};
        for (int x = 0; x < w * channels; ++x) {
            const int a = x >= channels ? row[x - channels] : 0;
            const int b = y ? row[x - stride] : 0;
            const int c = y && x >= channels ? row[x - stride - channels] : 0;
            const int p = a + b - c, da = std::abs(p - a), db = std::abs(p - b), dc = std::abs(p - c);
            const int paeth = da <= db && da <= dc ? a : db <= dc ? b : c;
            const int prediction[] = {0, a, b, (a + b) / 2, paeth};
            row[x] += uchar(prediction[filter]);
        }
        auto *out = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < w; ++x) {
            auto *pixel = row + x * channels;
            out[x] = qRgba(pixel[2], pixel[1], pixel[0], channels == 4 ? pixel[3] : 255);
        }
    }
    return image;
}
