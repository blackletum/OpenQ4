"""Verify classic GUI wrapped text auto-fit uses renderer baselines for single-line, two-line, and vertically centered Russian text."""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from sound_settings import body

ROOT = Path(__file__).resolve().parents[2]

SUPPORT = r"""
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

template <class T> T Min(T a, T b) { return std::min(a, b); }
template <class T> T Max(T a, T b) { return std::max(a, b); }

static constexpr int VIRTUAL_HEIGHT = 480;
struct idVec4 { float x = 1.0f, y = 1.0f, z = 1.0f, w = 1.0f; };
struct idRectangle { float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f; };

template <class T>
struct idList : std::vector<T> {
    int Num() const { return static_cast<int>(this->size()); }
    void Append(const T& v) { this->push_back(v); }
};

struct idDeviceContext {
    static constexpr int ALIGN_VERTICAL_CENTER = 3;

    int DrawText(const char* text, float textScale, int textAlign, idVec4, idRectangle rectDraw, bool wrap,
                 int, bool calcOnly, idList<int>*, int, int, int, bool, float* measuredHeight = nullptr) {
        assert(calcOnly);
        if (measuredHeight != nullptr) {
            *measuredHeight = 0.0f;
        }
        if (text == nullptr || text[0] == '\0') {
            return 0;
        }
        const float lineHeight = 16.0f * textScale;
        const float lineAdvance = lineHeight * 1.25f;
        const float approxWidth = static_cast<float>(std::strlen(text)) * 10.0f * textScale;
        const int lines = wrap ? std::max(1, static_cast<int>(std::ceil(approxWidth / std::max(1.0f, rectDraw.w)))) : 1;
        const float firstBaseline = (textAlign == ALIGN_VERTICAL_CENTER)
            ? (rectDraw.y + rectDraw.h * 0.5f + lineHeight * 0.5f)
            : (rectDraw.y + lineHeight);
        const float lastBaseline = firstBaseline + static_cast<float>(lines - 1) * lineAdvance;
        if (measuredHeight != nullptr) {
            const float factor = (textAlign == ALIGN_VERTICAL_CENTER) ? 2.0f : 1.0f;
            *measuredHeight = lineHeight + factor * (lastBaseline - firstBaseline);
        }
        return 0;
    }
};
"""

MAIN = r"""
int main() {
    idDeviceContext dc;
    idVec4 white{1.0f, 1.0f, 1.0f, 1.0f};

    // Single 16-unit line in a 20-unit box keeps 100% scale.
    idRectangle singleBox{0.0f, 0.0f, 300.0f, 20.0f};
    const float singleScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT", 1.0f, 0, white, singleBox, 0, 0);
    assert(std::fabs(singleScale - 1.0f) < 1e-5f);

    // Two 16-unit lines at width 50: Top fits at 36 and shrinks at 35.75;
    // Vertical center fits at 56 and shrinks at 55.75.
    idRectangle twoLineBox{0.0f, 0.0f, 50.0f, 36.0f};
    const float twoLineScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT SYS", 1.0f, 0, white, twoLineBox, 0, 0);
    assert(std::fabs(twoLineScale - 1.0f) < 1e-5f);

    idRectangle twoLineTightTop{0.0f, 0.0f, 50.0f, 35.75f};
    const float twoLineTightTopScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT SYS", 1.0f, 0, white, twoLineTightTop, 0, 0);
    assert(twoLineTightTopScale < 1.0f && twoLineTightTopScale >= 0.08f);

    idRectangle twoLineCenterBox{0.0f, 0.0f, 50.0f, 56.0f};
    const float twoLineCenterScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT SYS", 1.0f, idDeviceContext::ALIGN_VERTICAL_CENTER, white, twoLineCenterBox, 0, 0);
    assert(std::fabs(twoLineCenterScale - 1.0f) < 1e-5f);

    idRectangle twoLineTightCenter{0.0f, 0.0f, 50.0f, 55.75f};
    const float twoLineTightCenterScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT SYS", 1.0f, idDeviceContext::ALIGN_VERTICAL_CENTER, white, twoLineTightCenter, 0, 0);
    assert(twoLineTightCenterScale < 1.0f && twoLineTightCenterScale >= 0.08f);

    // Vertically centered Russian monitor string ("TRACK OFFLINE") wrapping onto 3 lines:
    // doubling (lastBaseline - firstBaseline) shrinks the scale so the bottom line stays inside the box.
    idRectangle centeredBox{0.0f, 0.0f, 100.0f, 70.0f};
    const char* ruMonitorText = "\xD0\x9F\xD0\xA3\xD0\xA2\xD0\xAC \xD0\x9D\xD0\x95 \xD0\x92 \xD0\xA1\xD0\x95\xD0\xA2\xD0\x98";
    const float fittedScale = openQ4_FitWrappedClassicTextScale(&dc, ruMonitorText, 1.0f, idDeviceContext::ALIGN_VERTICAL_CENTER, white, centeredBox, 0, 0);
    assert(fittedScale < 1.0f && fittedScale >= 0.08f);

    float finalNeededHeight = 0.0f;
    dc.DrawText(ruMonitorText, fittedScale, idDeviceContext::ALIGN_VERTICAL_CENTER, white, centeredBox, true, -1, true, nullptr, 0, 0, 0, false, &finalNeededHeight);
    assert(finalNeededHeight <= centeredBox.h);

    // A centered box extending below the monitor must use its visible center
    // when drawn too. The unclipped center alone would be at y=480.
    idRectangle monitor{0.0f, 420.0f, 50.0f, 120.0f};
    const float edgeScale = openQ4_FitWrappedClassicTextScale(&dc, "LIFT SYS", 1.0f, idDeviceContext::ALIGN_VERTICAL_CENTER, white, monitor, 0, 0);
    assert(monitor.y == 420.0f && monitor.h == 56.0f);
    assert(edgeScale == 1.0f);
    const float lastBaseline = monitor.y + (monitor.h + 16.0f * edgeScale) * 0.5f + 20.0f * edgeScale;
    assert(lastBaseline == VIRTUAL_HEIGHT - 4.0f);

    std::printf("classic_gui_text_autofit: PASS (single=%.3f, twoLine=%.3f, centeredRu=%.3f, height=%.1f<=%.1f)\n",
                singleScale, twoLineScale, fittedScale, finalNeededHeight, centeredBox.h);
    return 0;
}
"""


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT / "src/ui/Window.cpp")
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    source = args.source.read_text(encoding="utf-8")
    func = body(source, "static float openQ4_FitWrappedClassicTextScale(")
    compiler = os.environ.get("CXX") or next((path for name in ("clang++", "g++", "c++") if (path := shutil.which(name))), None)
    if compiler is None:
        raise RuntimeError("a C++ compiler is required")
    flags = ["-std=c++17", "-Wall", "-Wextra", "-Wno-missing-field-initializers"]
    if args.sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    (ROOT / ".tmp").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="gui-autofit-", dir=ROOT / ".tmp") as directory:
        source_path, binary = Path(directory) / "autofit.cpp", Path(directory) / "autofit.exe"
        source_path.write_text(SUPPORT + "\n" + func + "\n" + MAIN, encoding="utf-8")
        subprocess.run([compiler, *flags, str(source_path), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
