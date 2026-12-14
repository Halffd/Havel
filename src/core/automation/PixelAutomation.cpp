#include "PixelAutomation.hpp"

#ifdef HAVE_OPENCV
#ifdef COUNT
#undef COUNT
#endif
#ifdef EPS
#undef EPS
#endif
#include <opencv2/opencv.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/highgui.hpp>
#endif

#include "core/ocr/OCR.hpp"
#include "core/io/IO.hpp"
#include "core/automation/ScreenCapture.hpp"
#include "core/window/WindowManager.hpp"
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <thread>

#ifdef LINUX_USED
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#endif

namespace havel {

// ============================================================================
// Color Implementation
// ============================================================================

Color Color::fromHex(const std::string &hex) {
    std::string h = hex;
    if (!h.empty() && h[0] == '#') {
        h = h.substr(1);
    }

    Color result;
    if (h.length() >= 6) {
        result.r = std::stoi(h.substr(0, 2), nullptr, 16);
        result.g = std::stoi(h.substr(2, 2), nullptr, 16);
        result.b = std::stoi(h.substr(4, 2), nullptr, 16);
        if (h.length() >= 8) {
            result.a = std::stoi(h.substr(6, 2), nullptr, 16);
        }
    }
    return result;
}

std::string Color::toHex() const {
    char buf[32];
    if (a == 255) {
        snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
    } else {
        snprintf(buf, sizeof(buf), "#%02X%02X%02X%02X", r, g, b, a);
    }
    return std::string(buf);
}

bool Color::IsNear(const Color &other, int tolerance) const {
    return std::abs(r - other.r) <= tolerance &&
           std::abs(g - other.g) <= tolerance &&
           std::abs(b - other.b) <= tolerance;
}

int Color::distance(const Color &other) const {
    return std::abs(r - other.r) + std::abs(g - other.g) + std::abs(b - other.b);
}

// ============================================================================
// ScreenRegion Implementation
// ============================================================================

ScreenRegion ScreenRegion::fullScreen() {
    // The Qt implementation of the screen provider lives in havel_gui; with no
    // provider registered this falls back to the same 1920x1080 as before.
    if (const ScreenProvider *provider = screenProvider()) {
        ScreenBounds bounds;
        if (provider->bounds(bounds)) {
            return ScreenRegion(bounds.x, bounds.y, bounds.w, bounds.h);
        }
    }
    return ScreenRegion(0, 0, 1920, 1080);
}

// ============================================================================
// ImageMatch Implementation
// ============================================================================

void ImageMatch::click(const std::string &button) const {
    (void)button;
}

void ImageMatch::moveTo() const {
}

// ============================================================================
// PixelAutomation::Impl - OpenCV internals hidden from header
// ============================================================================

struct PixelAutomation::Impl {
#ifdef HAVE_OPENCV
    struct ScreenshotCache {
        cv::Mat cachedScreenshot;
        std::chrono::steady_clock::time_point captureTime;
        int expiryMs = 0;

        // Screen pixels come from whichever platform registered a provider; the
        // Qt one is in havel_gui. With none registered there is nothing to
        // cache, which is the same state the old code reached when
        // primaryScreen() was null.
        void grabInto(const ScreenBounds &region) {
            if (const ScreenProvider *provider = screenProvider()) {
                ScreenPixels pixels;
                if (provider->capture(region, pixels) && pixels.w > 0 &&
                    pixels.h > 0) {
                    // Copy into a Mat that owns its buffer before cvtColor runs,
                    // so the cache never aliases the provider's std::vector -
                    // that vector dies with this call, and depending on
                    // cvtColor's dst reallocation to rescue the alias would be
                    // an implementation detail, not a guarantee.
                    cachedScreenshot = cv::Mat(
                        pixels.h, pixels.w, CV_8UC4,
                        static_cast<size_t>(pixels.w) * 4);
                    std::memcpy(cachedScreenshot.ptr<uchar>(),
                                pixels.bgra.data(), pixels.bgra.size());
                    cv::cvtColor(cachedScreenshot, cachedScreenshot,
                                 cv::COLOR_BGRA2BGR);
                }
            }
            captureTime = std::chrono::steady_clock::now();
        }

        void capture() {
            grabInto({});
        }

        void captureRegion(const ScreenRegion &region) {
            grabInto({region.x, region.y, region.w, region.h});
        }

        const cv::Mat &get() const { return cachedScreenshot; }
        bool isValid() const { return !cachedScreenshot.empty(); }
        void clear() { cachedScreenshot.release(); }
        void setExpiry(int ms) { expiryMs = ms; }

        bool isExpired() const {
            if (expiryMs <= 0) return false;
            auto now = std::chrono::steady_clock::now();
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - captureTime).count();
            return elapsed > expiryMs;
        }
    };

    ScreenshotCache cache;
    bool cacheEnabled = false;

    struct TemplateMatch {
        int x = 0, y = 0;
        float confidence = 0.0f;
    };

    cv::Mat captureScreenInternal() {
        if (cacheEnabled && cache.isValid() && !cache.isExpired()) {
            return cache.get().clone();
        }
        cache.capture();
        return cache.get().clone();
    }

    cv::Rect toCvRect(const ScreenRegion &r) const {
        return cv::Rect(r.x, r.y, r.w, r.h);
    }

    std::vector<TemplateMatch> matchTemplate(const cv::Mat &screen,
                                             const cv::Mat &templateImg,
                                             float threshold) {
        return matchTemplateImpl(screen, templateImg, threshold, nullptr);
    }

    // The same match, but with a TRANSPARENCY MASK over the template.
    //
    // AHK's ImageSearch supports "*Trans<rgb>": template pixels of that
    // colour are transparent and match whatever is under them on screen.
    // OpenCV expresses that as a mask: a mask pixel of 0 means "ignore this
    // template pixel", 255 means "compare it". The mask is built on the
    // template's own pixel values, and TM_CCORR_NORMED is used because
    // TM_CCOEFF_NORMED computes a mean over the mask area in a way that
    // makes a fully-masked region degenerate.
    std::vector<TemplateMatch> matchTemplateMasked(const cv::Mat &screen,
                                                   const cv::Mat &templateImg,
                                                   float threshold,
                                                   const cv::Mat &mask) {
        return matchTemplateImpl(screen, templateImg, threshold, &mask);
    }

    std::vector<TemplateMatch> matchTemplateImpl(const cv::Mat &screen,
                                                 const cv::Mat &templateImg,
                                                 float threshold,
                                                 const cv::Mat *mask) {
        std::vector<TemplateMatch> matches;
        if (screen.empty() || templateImg.empty()) return matches;

        cv::Mat screenGray, templateGray;
        if (screen.channels() > 1) {
            cv::cvtColor(screen, screenGray, cv::COLOR_BGR2GRAY);
        } else {
            screenGray = screen;
        }
        if (templateImg.channels() > 1) {
            cv::cvtColor(templateImg, templateGray, cv::COLOR_BGR2GRAY);
        } else {
            templateGray = templateImg;
        }

        cv::Mat result;
        if (mask) {
            cv::matchTemplate(screenGray, templateGray, result,
                              cv::TM_CCORR_NORMED, *mask);
        } else {
            cv::matchTemplate(screenGray, templateGray, result, cv::TM_CCOEFF_NORMED);
        }

        cv::Mat matchLocations;
        cv::findNonZero(result >= threshold, matchLocations);
        if (matchLocations.empty()) return matches;

        std::vector<cv::Point> points;
        matchLocations.convertTo(points, CV_32S);

        std::vector<bool> kept(points.size(), true);
        int minDistance = std::max(templateGray.cols, templateGray.rows) / 2;

        for (size_t i = 0; i < points.size(); i++) {
            if (!kept[i]) continue;
            for (size_t j = i + 1; j < points.size(); j++) {
                if (!kept[j]) continue;
                int dx = points[i].x - points[j].x;
                int dy = points[i].y - points[j].y;
                if (std::abs(dx) < minDistance && std::abs(dy) < minDistance) {
                    float confI = result.at<float>(points[i].y, points[i].x);
                    float confJ = result.at<float>(points[j].y, points[j].x);
                    if (confI < confJ) kept[i] = false;
                    else kept[j] = false;
                }
            }
        }

        for (size_t i = 0; i < points.size(); i++) {
            if (kept[i]) {
                TemplateMatch res;
                res.x = points[i].x;
                res.y = points[i].y;
                res.confidence = result.at<float>(points[i].y, points[i].x);
                matches.push_back(res);
            }
        }
        return matches;
    }
#else
    bool cacheEnabled = false;
#endif // HAVE_OPENCV
};

// ============================================================================
// PixelAutomation Implementation
// ============================================================================

PixelAutomation::PixelAutomation() : impl_(std::make_unique<Impl>()) {}
PixelAutomation::~PixelAutomation() = default;

Color PixelAutomation::getPixel(int x, int y) {
    const ScreenProvider *provider = screenProvider();
    if (!provider) return Color(0, 0, 0);

    bool cursorHidden = false;

#ifdef LINUX_USED
    // Never force display initialization from here. A caller that injects a
    // ScreenProvider (unit tests, headless/daemon mode) must not open a
    // connection to the X server just to hide the cursor. In normal desktop use
    // the display is already open by the time a hotkey fires, so the cursor is
    // still hidden before the grab.
    Display *display = havel::DisplayManager::IsInitialized()
                           ? havel::DisplayManager::GetDisplay()
                           : nullptr;
    if (display) {
        Window root, child;
        int rootX, rootY, winX, winY;
        unsigned int mask;
        if (XQueryPointer(display, DefaultRootWindow(display), &root, &child,
                          &rootX, &rootY, &winX, &winY, &mask)) {
            if (std::abs(rootX - x) < 10 && std::abs(rootY - y) < 10) {
                // The cursor would otherwise be sampled as the pixel under test.
                XFixesHideCursor(display, DefaultRootWindow(display));
                XFlush(display);
                cursorHidden = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
    }
#endif

    // A 3x3 grab, sampled at its centre - what the old QScreen::grabWindow call
    // did, so the coordinates line up with the old behaviour.
    constexpr int captureSize = 3;
    const ScreenBounds region{x - 1, y - 1, captureSize, captureSize};
    ScreenPixels pixels;
    const bool captured = provider->capture(region, pixels);

#ifdef LINUX_USED
    if (cursorHidden) {
        XFixesShowCursor(display, DefaultRootWindow(display));
        XFlush(display);
    }
#endif

    if (!captured || pixels.w < captureSize || pixels.h < captureSize)
        return Color(0, 0, 0);

    // bgra is blue, green, red, alpha in memory order.
    const size_t offset = (static_cast<size_t>(1) * pixels.w + 1) * 4;
    return Color(pixels.bgra[offset + 2], pixels.bgra[offset + 1],
                 pixels.bgra[offset], pixels.bgra[offset + 3]);
}

bool PixelAutomation::pixelMatch(int x, int y, const Color &expectedColor, int tolerance) {
    Color actual = getPixel(x, y);
    return actual.IsNear(expectedColor, tolerance);
}

bool PixelAutomation::pixelMatch(int x, int y, const std::string &hexColor, int tolerance) {
    Color expected = Color::fromHex(hexColor);
    Color actual = getPixel(x, y);
    return actual.IsNear(expected, tolerance);
}

bool PixelAutomation::waitPixel(int x, int y, const Color &expectedColor, int tolerance, int timeout) {
    auto startTime = std::chrono::steady_clock::now();
    while (true) {
        if (pixelMatch(x, y, expectedColor, tolerance)) return true;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - startTime).count();
        if (elapsed >= timeout) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

bool PixelAutomation::waitPixel(int x, int y, const std::string &hexColor, int tolerance, int timeout) {
    Color expected = Color::fromHex(hexColor);
    return waitPixel(x, y, expected, tolerance, timeout);
}

ImageMatch PixelAutomation::findImage(const std::string &imagePath,
                                      const ScreenRegion &region,
                                      float threshold) {
#ifdef HAVE_OPENCV
    cv::Mat templateImg = cv::imread(imagePath);
    if (templateImg.empty()) return ImageMatch();

    cv::Mat screen;
    if (region.w > 0 && region.h > 0) {
        screen = impl_->captureScreenInternal()(impl_->toCvRect(region));
    } else {
        screen = impl_->captureScreenInternal();
    }

    auto matches = impl_->matchTemplate(screen, templateImg, threshold);
    if (matches.empty()) return ImageMatch();

    auto &best = matches[0];
    int offsetX = (region.w > 0) ? region.x : 0;
    int offsetY = (region.h > 0) ? region.y : 0;

        return ImageMatch(true, best.x + offsetX, best.y + offsetY,
                templateImg.cols, templateImg.rows, best.confidence);
#else
    (void)imagePath; (void)region; (void)threshold;
    return ImageMatch();
#endif
}

ImageMatch PixelAutomation::imageSearch(const std::string &imagePath,
                                        const ScreenRegion &region,
                                        const ImageSearchOptions &options) {
#ifdef HAVE_OPENCV
    // A template that cannot be loaded or decoded is a fatal configuration
    // error, not a "not on screen yet" state: the caller retries in a loop
    // and a malformed file would spin forever. Throw.
    cv::Mat templateImg = cv::imread(imagePath, cv::IMREAD_COLOR);
    if (templateImg.empty()) {
        throw std::runtime_error("imageSearch: cannot read template image: " + imagePath);
    }

    cv::Mat screen = impl_->captureScreenInternal();
    if (screen.empty()) return ImageMatch();
    if (region.w > 0 && region.h > 0) {
        screen = screen(impl_->toCvRect(region));
    }

    float threshold = options.confidenceThreshold();

    if (options.hasTransparency) {
        // Build the mask: template pixels equal to the transparency colour
        // are ignored (0), everything else is compared (255).
        //
        // The comparison is per channel with a small slack, because the
        // template is a PNG written by a game and the colour the caller
        // sampled off the screen can be off by a hair after any colour
        // conversion. A slack of 2 per channel is far below the 100-scale
        // AHK tolerance and still keeps visually distinct colours apart.
        const int slack = 2;
        cv::Mat mask(templateImg.size(), CV_8UC1, cv::Scalar(255));
        for (int y = 0; y < templateImg.rows; y++) {
            const cv::Vec3b *row = templateImg.ptr<cv::Vec3b>(y);
            uchar *maskRow = mask.ptr<uchar>(y);
            for (int x = 0; x < templateImg.cols; x++) {
                const cv::Vec3b &px = row[x];
                // OpenCV reads BGR; the Color struct is RGB.
                int dr = std::abs(static_cast<int>(px[2]) - options.transparency.r);
                int dg = std::abs(static_cast<int>(px[1]) - options.transparency.g);
                int db = std::abs(static_cast<int>(px[0]) - options.transparency.b);
                if (dr <= slack && dg <= slack && db <= slack) {
                    maskRow[x] = 0;
                }
            }
        }
        auto matches = impl_->matchTemplateMasked(screen, templateImg, threshold, mask);
        if (matches.empty()) return ImageMatch();
        auto &best = matches[0];
        int offsetX = (region.w > 0) ? region.x : 0;
        int offsetY = (region.h > 0) ? region.y : 0;
        return ImageMatch(true, best.x + offsetX, best.y + offsetY,
                          templateImg.cols, templateImg.rows, best.confidence);
    }

    auto matches = impl_->matchTemplate(screen, templateImg, threshold);
    if (matches.empty()) return ImageMatch();
    auto &best = matches[0];
    int offsetX = (region.w > 0) ? region.x : 0;
    int offsetY = (region.h > 0) ? region.y : 0;
    return ImageMatch(true, best.x + offsetX, best.y + offsetY,
                      templateImg.cols, templateImg.rows, best.confidence);
#else
    (void)imagePath;
    (void)region;
    (void)options;
    return ImageMatch();
#endif
}

ImageMatch PixelAutomation::waitImage(const std::string &imagePath,
                                      const ScreenRegion &region,
                                      int timeout, float threshold) {
    auto startTime = std::chrono::steady_clock::now();
    while (true) {
        ImageMatch match = findImage(imagePath, region, threshold);
        if (match.found) return match;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - startTime).count();
        if (elapsed >= timeout) return ImageMatch();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

bool PixelAutomation::existsImage(const std::string &imagePath,
                                  const ScreenRegion &region,
                                  float threshold) {
    return findImage(imagePath, region, threshold).found;
}

int PixelAutomation::countImage(const std::string &imagePath,
                                const ScreenRegion &region,
                                float threshold) {
#ifdef HAVE_OPENCV
    cv::Mat templateImg = cv::imread(imagePath);
    if (templateImg.empty()) return 0;

    cv::Mat screen;
    if (region.w > 0 && region.h > 0) {
        screen = impl_->captureScreenInternal()(impl_->toCvRect(region));
    } else {
        screen = impl_->captureScreenInternal();
    }

    auto matches = impl_->matchTemplate(screen, templateImg, threshold);
    return static_cast<int>(matches.size());
#else
    (void)imagePath; (void)region; (void)threshold;
    return 0;
#endif
}

std::vector<ImageMatch> PixelAutomation::findAllImage(const std::string &imagePath,
                                                      const ScreenRegion &region,
                                                      float threshold) {
#ifdef HAVE_OPENCV
    cv::Mat templateImg = cv::imread(imagePath);
    if (templateImg.empty()) return {};

    cv::Mat screen;
    if (region.w > 0 && region.h > 0) {
        screen = impl_->captureScreenInternal()(impl_->toCvRect(region));
    } else {
        screen = impl_->captureScreenInternal();
    }

    auto matches = impl_->matchTemplate(screen, templateImg, threshold);

    std::vector<ImageMatch> results;
    int offsetX = (region.w > 0) ? region.x : 0;
    int offsetY = (region.h > 0) ? region.y : 0;
    for (auto &match : matches) {
        results.emplace_back(match.x + offsetX, match.y + offsetY,
                             templateImg.cols, templateImg.rows, match.confidence);
    }
    return results;
#else
    (void)imagePath; (void)region; (void)threshold;
    return {};
#endif
}

std::string PixelAutomation::readText(const ScreenRegion &region) {
    return readText(region, "eng", "");
}

std::string PixelAutomation::readText(const ScreenRegion &region,
                                      const std::string &language,
                                      const std::string &whitelist) {
#ifdef HAVE_OPENCV
    cv::Mat screen;
    if (region.w > 0 && region.h > 0) {
        screen = impl_->captureScreenInternal()(impl_->toCvRect(region));
    } else {
        screen = impl_->captureScreenInternal();
    }

    screen = OCR::preprocessForText(screen);

    OCR::OCRConfig config;
    config.language = language;
    config.dataPath = "/usr/share/tessdata";
    config.psm = OCR::PageSegmentationMode::SINGLE_BLOCK;
    config.charWhitelist = whitelist;

    OCR ocr(config);
    OCR::OCRResult result = ocr.recognize(screen);
    return result.text;
#else
    (void)region; (void)language; (void)whitelist;
    return "";
#endif
}

void PixelAutomation::setCacheEnabled(bool enabled, int expiryMs) {
    impl_->cacheEnabled = enabled;
#ifdef HAVE_OPENCV
    if (enabled) impl_->cache.setExpiry(expiryMs);
#else
    (void)expiryMs;
#endif
}

void PixelAutomation::captureScreen() {
#ifdef HAVE_OPENCV
    impl_->cache.capture();
#endif
}

void PixelAutomation::clearCache() {
#ifdef HAVE_OPENCV
    impl_->cache.clear();
#endif
}

ScreenRegion PixelAutomation::region(int x, int y, int w, int h) {
    return ScreenRegion(x, y, w, h);
}

ScreenRegion PixelAutomation::fullScreen() {
    return ScreenRegion::fullScreen();
}

} // namespace havel
