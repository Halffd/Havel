#pragma once

#include "havel-lang/common/Export.hpp"
#include <string>
#include <memory>
#include <vector>
#include <chrono>

// No Qt here. This header is included by HostAPI.cpp in the language archive,
// which Qt-free hosts link, so it must not name a Qt type. Screen access goes
// through core/automation/ScreenCapture.hpp, whose Qt half lives in havel_gui.

namespace havel {

// HAVEL_EXPORT: the pixel module plugin resolves Color::fromHex from the
// host executable; without the attribute the symbol compiles hidden and
// dlopen fails with an undefined symbol.
struct HAVEL_EXPORT Color {
    int r = 0, g = 0, b = 0, a = 255;

    Color() = default;
    Color(int r, int g, int b, int a = 255) : r(r), g(g), b(b), a(a) {}

    static Color fromHex(const std::string& hex);
    std::string toHex() const;
    bool IsNear(const Color& other, int tolerance = 0) const;
    int distance(const Color& other) const;
};

struct ScreenRegion {
    int x = 0, y = 0, w = 0, h = 0;

    ScreenRegion() = default;
    ScreenRegion(int x, int y, int w, int h) : x(x), y(y), w(w), h(h) {}

    static ScreenRegion fullScreen();
};

struct ImageMatch {
    bool found = false;
    int x = 0, y = 0, w = 0, h = 0;
    float confidence = 0.0f;

    ImageMatch() = default;
    ImageMatch(bool found, int x, int y, int w, int h, float conf = 1.0f)
    : found(found), x(x), y(y), w(w), h(h), confidence(conf) {}

    int centerX() const { return x + w / 2; }
    int centerY() const { return y + h / 2; }

    void click(const std::string& button = "left") const;
    void moveTo() const;
};

struct PixelMatch {
    bool matched = false;
    Color color;
    int x = 0, y = 0;

    PixelMatch() = default;
    PixelMatch(bool m, const Color& c, int x, int y)
        : matched(m), color(c), x(x), y(y) {}
};

// Image search options - the AHK ImageSearch shape. Mirrors the host-side
// ImageSearchOptions; the core has its own Color type.
struct ImageSearchOptions {
    int tolerance = 0;
    Color transparency;
    bool hasTransparency = false;

    ImageSearchOptions() = default;
    ImageSearchOptions(int tol, const Color& trans, bool hasTrans)
        : tolerance(tol), transparency(trans), hasTransparency(hasTrans) {}

    // The OpenCV confidence threshold this tolerance maps to. AHK's "*N"
    // tolerance is 0..100 with 100 the loosest.
    float confidenceThreshold() const {
        if (tolerance <= 0)
            return 1.0f;
        if (tolerance >= 100)
            return 0.0f;
        return 1.0f - static_cast<float>(tolerance) / 100.0f;
    }
};

class HAVEL_EXPORT PixelAutomation {
public:
    PixelAutomation();
    ~PixelAutomation();

    Color getPixel(int x, int y);
    bool pixelMatch(int x, int y, const Color& expectedColor, int tolerance = 0);
    bool pixelMatch(int x, int y, const std::string& hexColor, int tolerance = 0);
    bool waitPixel(int x, int y, const Color& expectedColor, int tolerance = 0, int timeout = 5000);
    bool waitPixel(int x, int y, const std::string& hexColor, int tolerance = 0, int timeout = 5000);

    ImageMatch findImage(const std::string& imagePath,
                         const ScreenRegion& region = ScreenRegion(),
                         float threshold = 0.9f);
    // The AHK-shaped search: region + tolerance + transparency. Throws when
    // the template cannot be loaded or decoded (a malformed template is a
    // fatal configuration error), and reports found=false when the template
    // is valid but simply not on screen.
    ImageMatch imageSearch(const std::string& imagePath,
                           const ScreenRegion& region,
                           const ImageSearchOptions& options);
    ImageMatch waitImage(const std::string& imagePath,
                         const ScreenRegion& region = ScreenRegion(),
                         int timeout = 5000,
                         float threshold = 0.9f);
    bool existsImage(const std::string& imagePath,
                     const ScreenRegion& region = ScreenRegion(),
                     float threshold = 0.9f);
    int countImage(const std::string& imagePath,
                   const ScreenRegion& region = ScreenRegion(),
                   float threshold = 0.9f);
    std::vector<ImageMatch> findAllImage(const std::string& imagePath,
                                         const ScreenRegion& region = ScreenRegion(),
                                         float threshold = 0.9f);

    std::string readText(const ScreenRegion& region = ScreenRegion());
    std::string readText(const ScreenRegion& region,
                         const std::string& language,
                         const std::string& whitelist = "");

    void setCacheEnabled(bool enabled, int expiryMs = 100);
    void captureScreen();
    void clearCache();

    static ScreenRegion region(int x, int y, int w, int h);
    static ScreenRegion fullScreen();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace havel
