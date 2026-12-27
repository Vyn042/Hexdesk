#pragma once
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objidl.h>
#include <shlwapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
namespace Gdiplus { using std::min; using std::max; }
#include <dwmapi.h>
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shlwapi.lib")

namespace hexdesk {
namespace ui {

using namespace Gdiplus;

namespace col {
constexpr uint32_t bg = 0x0A0A0C, edge = 0x1C1C21;
constexpr uint32_t card = 0x101014, card_line = 0x232329;
constexpr uint32_t tile = 0x08080A, tile_line = 0x222228;
constexpr uint32_t focus = 0x4A4A52;
constexpr uint32_t btn = 0x16161A, btn_line = 0x2A2A30;
constexpr uint32_t btn_hi = 0x1F1F24, btn_line_hi = 0x3A3A40;
constexpr uint32_t hover = 0x17171B;
constexpr uint32_t off = 0x1A1A1F;
constexpr uint32_t red = 0x2A1414, red_line = 0x5C2828, red_hi = 0x3A1A1A, red_line_hi = 0x7A3434, red_text = 0xFCA5A5;
constexpr uint32_t white = 0xFFFFFF, white_hi = 0xE6E6E8, ink = 0x0A0A0C;
constexpr uint32_t text = 0xFFFFFF, soft = 0xE6E6E8, dim = 0xB4B4BB, muted = 0x8B8B93, faint = 0x6B6B74;
constexpr uint32_t ok = 0x4ADE80, warn = 0xFBBF24;
}

inline Color C(uint32_t rgb, BYTE a = 255) { return Color(a, (rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }
inline COLORREF CR(uint32_t rgb) { return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }
inline uint32_t mix(uint32_t a, uint32_t b, float t) {
    auto part = [&](int at) {
        const float x = (float)((a >> at) & 255), y = (float)((b >> at) & 255);
        return (uint32_t)std::lround(x + (y - x) * t) << at;
    };
    return part(16) | part(8) | part(0);
}

inline void init() {
    static std::once_flag once;
    std::call_once(once, [] {
        GdiplusStartupInput in;
        ULONG_PTR token;
        GdiplusStartup(&token, &in, nullptr);
    });
}

inline void dress(HWND h) {
    BOOL on = TRUE;
    DwmSetWindowAttribute(h, 20, &on, sizeof on);
    COLORREF cap = CR(col::bg), txt = CR(col::muted), border = CR(col::edge);
    DwmSetWindowAttribute(h, 35, &cap, sizeof cap);
    DwmSetWindowAttribute(h, 36, &txt, sizeof txt);
    DwmSetWindowAttribute(h, 34, &border, sizeof border);
    int corner = 2;
    DwmSetWindowAttribute(h, 33, &corner, sizeof corner);
}

inline int window_dpi(HWND h) {
    typedef UINT(WINAPI * GetDpi)(HWND);
    static auto f = (GetDpi)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (f && h) return (int)f(h);
    HDC dc = GetDC(nullptr);
    int d = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return d;
}

struct Blob { void* p = nullptr; DWORD n = 0; };
inline Blob resource(const wchar_t* name) {
    HRSRC r = FindResourceW(nullptr, name, RT_RCDATA);
    HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
    return h ? Blob{LockResource(h), SizeofResource(nullptr, r)} : Blob{};
}

struct Face {
    const wchar_t* name;
    std::unique_ptr<FontFamily> family;
    INT style;
};
struct Faces { Face bold, semi, medium, mono; };
inline const Faces& faces() {
    static const Faces* all = [] {
        auto* own = new PrivateFontCollection;
        for (const wchar_t* n : {L"POPPINS_BOLD", L"POPPINS_SEMI", L"POPPINS_MEDIUM", L"JETBRAINS_MONO"}) {
            const Blob b = resource(n);
            DWORD count = 0;
            if (!b.p) continue;
            own->AddMemoryFont(b.p, (INT)b.n);
            AddFontMemResourceEx(b.p, b.n, nullptr, &count);
        }
        auto pick = [own](INT style, const wchar_t* embedded, std::initializer_list<const wchar_t*> system) {
            auto f = std::make_unique<FontFamily>(embedded, own);
            if (f->IsAvailable()) return Face{embedded, std::move(f), style};
            for (const wchar_t* n : system) {
                f = std::make_unique<FontFamily>(n);
                if (f->IsAvailable()) return Face{n, std::move(f), FontStyleRegular};
            }
            return Face{L"Segoe UI", std::unique_ptr<FontFamily>(FontFamily::GenericSansSerif()->Clone()), FontStyleRegular};
        };
        const auto strong = {L"Segoe UI Variable Text Semibold", L"Segoe UI Semibold", L"Segoe UI"};
        return new Faces{pick(FontStyleBold, L"Poppins", strong), pick(FontStyleRegular, L"Poppins SemiBold", strong),
                         pick(FontStyleRegular, L"Poppins Medium", {L"Segoe UI Variable Text", L"Segoe UI"}),
                         pick(FontStyleRegular, L"JetBrains Mono Medium", {L"Cascadia Mono", L"Consolas"})};
    }();
    return *all;
}

struct Type {
    std::unique_ptr<Font> font;
    float px = 0, ascent = 0;
    Type() = default;
    Type(const Face& f, float size) : px(size) {
        static std::mutex mu;
        std::lock_guard<std::mutex> lk(mu);
        font = std::make_unique<Font>(f.family.get(), size, f.style, UnitPixel);
        ascent = size * f.family->GetCellAscent(f.style) / std::max<UINT16>(1, f.family->GetEmHeight(f.style));
    }
};

struct Fonts {
    Type title, name, big, strong, strong_sm, tag, body, sm, tiny, code, digits, mono, mono_sm;
    explicit Fonts(float s)
        : title(faces().bold, 18 * s), name(faces().bold, 16 * s), big(faces().semi, 28 * s), strong(faces().semi, 14 * s), strong_sm(faces().semi, 12 * s),
          tag(faces().semi, 11 * s), body(faces().medium, 13 * s), sm(faces().medium, 12 * s), tiny(faces().medium, 11 * s),
          code(faces().mono, 34 * s), digits(faces().mono, 16 * s), mono(faces().mono, 12 * s), mono_sm(faces().mono, 11 * s) {}
};

inline RectF rect(float s, float x, float y, float w, float h) {
    const float l = std::round(x * s), t = std::round(y * s);
    return RectF(l, t, std::round((x + w) * s) - l, std::round((y + h) * s) - t);
}

inline void round_path(GraphicsPath& p, const RectF& r, float rad) {
    rad = std::min(rad, std::min(r.Width, r.Height) / 2);
    float d = rad * 2;
    p.Reset();
    if (rad <= 0.5f) { p.AddRectangle(r); return; }
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
}
inline void fill_round(Graphics& g, const RectF& r, float rad, uint32_t c) {
    GraphicsPath p;
    round_path(p, r, rad);
    SolidBrush b(C(c));
    g.FillPath(&b, &p);
}
inline void stroke_round(Graphics& g, const RectF& r, float rad, uint32_t c) {
    GraphicsPath p;
    round_path(p, RectF(r.X + 0.5f, r.Y + 0.5f, r.Width - 1, r.Height - 1), rad);
    Pen pen(C(c), 1);
    g.DrawPath(&pen, &p);
}
inline void box(Graphics& g, const RectF& r, float rad, uint32_t fill, uint32_t line) {
    fill_round(g, r, rad, fill);
    stroke_round(g, r, rad, line);
}

namespace ico {
constexpr const char *minimize = "M5 12h14", *close = "M6 6l12 12M18 6L6 18", *back = "M19 12H5M11 6l-6 6 6 6",
                     *upload = "M12 3v12M7 8l5-5 5 5|M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-2",
                     *screen = "R3 4 18 12 2|M8 20h8M12 16v4", *user = "O12 8 4|M4 21c0-4.4 3.6-7 8-7s8 2.6 8 7",
                     *sound = "M11 5L6.5 9H3v6h3.5L11 19z|M15 9a4.2 4.2 0 0 1 0 6|M18 6a8.5 8.5 0 0 1 0 12",
                     *mute = "M11 5L6.5 9H3v6h3.5L11 19z|M16 9.5l5 5M21 9.5l-5 5",
                     *gear = "O12 12 3|M19.4 15a1.7 1.7 0 0 0 .3 1.8l.1.1a2 2 0 1 1-2.8 2.8l-.1-.1a1.7 1.7 0 0 0-1.8-.3 1.7 1.7 0 0 0-1 1.5V21a2 "
                             "2 0 1 1-4 0v-.1a1.7 1.7 0 0 0-1.1-1.5 1.7 1.7 0 0 0-1.8.3l-.1.1a2 2 0 1 1-2.8-2.8l.1-.1a1.7 1.7 0 0 0 .3-1.8 1.7 "
                             "1.7 0 0 0-1.5-1H3a2 2 0 1 1 0-4h.1a1.7 1.7 0 0 0 1.5-1.1 1.7 1.7 0 0 0-.3-1.8l-.1-.1a2 2 0 1 1 2.8-2.8l.1.1a1.7 "
                             "1.7 0 0 0 1.8.3H9a1.7 1.7 0 0 0 1-1.5V3a2 2 0 1 1 4 0v.1a1.7 1.7 0 0 0 1 1.5 1.7 1.7 0 0 0 1.8-.3l.1-.1a2 2 0 1 "
                             "1 2.8 2.8l-.1.1a1.7 1.7 0 0 0-.3 1.8V9a1.7 1.7 0 0 0 1.5 1H21a2 2 0 1 1 0 4h-.1a1.7 1.7 0 0 0-1.5 1z";
}

class IconPath {
public:
    IconPath(GraphicsPath& out, const char* d) : out_(out), d_(d) {
        for (char c = 0; skip(), *d_ && *d_ != '|';) {
            const char* before = d_;
            if (std::isalpha((unsigned char)*d_)) c = *d_++;
            step(c);
            if (d_ == before) d_++;
            if (c == 'M') c = 'L';
            if (c == 'm') c = 'l';
        }
        flush(false);
    }

private:
    GraphicsPath& out_;
    const char* d_;
    std::vector<PointF> pts_;
    PointF at_{0, 0}, start_{0, 0}, ctrl_{0, 0};

    void skip() { while (*d_ == ' ' || *d_ == ',') d_++; }
    float num() {
        skip();
        std::string s;
        if (*d_ == '-' || *d_ == '+') s += *d_++;
        for (bool dot = false; std::isdigit((unsigned char)*d_) || (*d_ == '.' && !dot); s += *d_++) dot |= *d_ == '.';
        return std::strtof(s.c_str(), nullptr);
    }
    PointF point(const PointF& from) { const float x = num(), y = num(); return PointF(from.X + x, from.Y + y); }
    void line(const PointF& p) { at_ = ctrl_ = p; pts_.push_back(p); }
    void flush(bool closed) {
        if (pts_.size() >= 2) {
            out_.StartFigure();
            out_.AddLines(pts_.data(), (INT)pts_.size());
            if (closed) out_.CloseFigure();
        }
        pts_.clear();
    }
    void curve(const PointF& a, const PointF& b, const PointF& to) {
        const PointF o = at_;
        for (int i = 1; i <= 12; i++) {
            const float t = i / 12.0f, u = 1 - t;
            line(PointF(u * u * u * o.X + 3 * u * u * t * a.X + 3 * u * t * t * b.X + t * t * t * to.X,
                        u * u * u * o.Y + 3 * u * u * t * a.Y + 3 * u * t * t * b.Y + t * t * t * to.Y));
        }
        ctrl_ = b;
    }
    void arc(float r, bool large, bool sweep, const PointF& to) {
        const PointF o = at_;
        const float dx = to.X - o.X, dy = to.Y - o.Y, d = std::sqrt(dx * dx + dy * dy);
        if (d < 1e-4f) return;
        r = std::max(r, d / 2);
        const float h = std::sqrt(std::max(0.0f, r * r - d * d / 4)) * (large == sweep ? -1 : 1);
        const float cx = (o.X + to.X) / 2 - h * dy / d, cy = (o.Y + to.Y) / 2 + h * dx / d;
        const float a0 = std::atan2(o.Y - cy, o.X - cx), turn = 6.2831853f;
        float da = std::atan2(to.Y - cy, to.X - cx) - a0;
        if (sweep && da < 0) da += turn;
        if (!sweep && da > 0) da -= turn;
        const int n = std::max(2, (int)std::ceil(std::fabs(da) / 0.2f));
        for (int i = 1; i < n; i++) line(PointF(cx + r * std::cos(a0 + da * i / n), cy + r * std::sin(a0 + da * i / n)));
        line(to);
    }
    void step(char c) {
        const PointF o = std::islower((unsigned char)c) ? at_ : PointF(0, 0);
        switch (std::toupper((unsigned char)c)) {
            case 'M': flush(false); line(point(o)); start_ = at_; break;
            case 'L': line(point(o)); break;
            case 'H': line(PointF(o.X + num(), at_.Y)); break;
            case 'V': line(PointF(at_.X, o.Y + num())); break;
            case 'C': { const PointF a = point(o), b = point(o), p = point(o); curve(a, b, p); break; }
            case 'S': { const PointF a(2 * at_.X - ctrl_.X, 2 * at_.Y - ctrl_.Y), b = point(o), p = point(o); curve(a, b, p); break; }
            case 'A': {
                const float r = num();
                num(); num();
                const bool large = num() != 0, sweep = num() != 0;
                arc(r, large, sweep, point(o));
                break;
            }
            case 'Z': flush(true); at_ = ctrl_ = start_; break;
        }
    }
};

inline void icon(Graphics& g, const char* shape, const RectF& r, float size, uint32_t c, float stroke = 2) {
    GraphicsPath p;
    for (const char* e = shape; e; e = std::strchr(e, '|')) {
        if (*e == '|') e++;
        if (*e == 'R' || *e == 'O') {
            float v[5] = {};
            char* next = const_cast<char*>(e + 1);
            for (int i = 0; i < (*e == 'R' ? 5 : 3); i++) v[i] = std::strtof(next, &next);
            GraphicsPath one;
            if (*e == 'R') round_path(one, RectF(v[0], v[1], v[2], v[3]), v[4]);
            else one.AddEllipse(v[0] - v[2], v[1] - v[2], 2 * v[2], 2 * v[2]);
            p.AddPath(&one, FALSE);
        } else {
            IconPath(p, e);
        }
    }
    const float k = size / 24;
    Matrix m(k, 0, 0, k, std::round(r.X + (r.Width - size) / 2), std::round(r.Y + (r.Height - size) / 2));
    p.Transform(&m);
    Pen pen(C(c), stroke * k);
    pen.SetLineJoin(LineJoinRound);
    pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
    g.DrawPath(&pen, &p);
}

enum Align { LEFT = 0, CENTER = 1, RIGHT = 2 };

inline void text(Graphics& g, const std::wstring& s, const Type& f, const RectF& r, uint32_t c, int align = LEFT) {
    StringFormat fmt(StringFormat::GenericTypographic());
    fmt.SetAlignment(align == CENTER ? StringAlignmentCenter : align == RIGHT ? StringAlignmentFar : StringAlignmentNear);
    fmt.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsNoClip);
    const float base = std::round(r.Y + (r.Height + 0.7f * f.px) / 2);
    SolidBrush b(C(c));
    g.DrawString(s.c_str(), (INT)s.size(), f.font.get(), RectF(r.X, base - f.ascent, r.Width, 2 * f.px), &fmt, &b);
}

inline float text_width(Graphics& g, const std::wstring& s, const Type& f) {
    RectF out;
    StringFormat fmt(StringFormat::GenericTypographic());
    fmt.SetFormatFlags(StringFormatFlagsMeasureTrailingSpaces | StringFormatFlagsNoWrap);
    g.MeasureString(s.c_str(), (INT)s.size(), f.font.get(), PointF(0, 0), &fmt, &out);
    return out.Width;
}

inline float paragraph(Graphics& g, const std::wstring& s, const Type& f, const RectF& r, uint32_t c, int align = CENTER) {
    StringFormat fmt(StringFormat::GenericTypographic());
    fmt.SetAlignment(align == CENTER ? StringAlignmentCenter : StringAlignmentNear);
    fmt.SetTrimming(StringTrimmingEllipsisWord);
    RectF used;
    g.MeasureString(s.c_str(), (INT)s.size(), f.font.get(), RectF(0, 0, r.Width, 1000), &fmt, &used);
    if (!c) return used.Height;
    fmt.SetFormatFlags(StringFormatFlagsNoClip);
    SolidBrush b(C(c));
    const float top = std::round(r.Y + std::max(0.0f, (r.Height - used.Height) / 2));
    g.DrawString(s.c_str(), (INT)s.size(), f.font.get(), RectF(r.X, top, r.Width, std::max(r.Height, used.Height)), &fmt, &b);
    return used.Height;
}

class Hover {
public:
    int over() const { return over_; }
    float of(int id) const {
        auto i = level_.find(id);
        const float t = i == level_.end() ? 0 : i->second;
        return t * t * (3 - 2 * t);
    }
    bool aim(int id) {
        if (id == over_) return false;
        over_ = id;
        if (id) level_[id];
        last_ = GetTickCount64();
        return true;
    }
    bool step() {
        const ULONGLONG now = GetTickCount64();
        const float d = (float)(now - last_) / 150;
        last_ = now;
        bool moving = false;
        for (auto i = level_.begin(); i != level_.end();) {
            const bool in = i->first == over_;
            i->second = in ? std::min(1.0f, i->second + d) : i->second - d;
            moving |= in ? i->second < 1 : i->second > 0;
            if (!in && i->second <= 0) i = level_.erase(i); else ++i;
        }
        return moving;
    }

private:
    int over_ = 0;
    std::map<int, float> level_;
    ULONGLONG last_ = 0;
};

inline void card(Graphics& g, const RectF& r, float s) { box(g, r, 12 * s, col::card, col::card_line); }

enum Look { PRIMARY, PLAIN, DANGER, OFF };
inline void button(Graphics& g, const RectF& r, const std::wstring& label, const Type& f, float hover, Look look, float s) {
    const float rad = (r.Height > 38 * s ? 10 : 9) * s;
    uint32_t ink = col::white;
    if (look == PRIMARY) { fill_round(g, r, rad, mix(col::white, col::white_hi, hover)); ink = col::ink; }
    if (look == PLAIN) box(g, r, rad, mix(col::btn, col::btn_hi, hover), mix(col::btn_line, col::btn_line_hi, hover));
    if (look == DANGER) { box(g, r, rad, mix(col::red, col::red_hi, hover), mix(col::red_line, col::red_line_hi, hover)); ink = col::red_text; }
    if (look == OFF) { box(g, r, rad, col::card, col::card_line); ink = col::faint; }
    text(g, label, f, r, ink, CENTER);
}

inline void icon_button(Graphics& g, const RectF& r, const char* shape, float hover, float s) {
    if (hover > 0) fill_round(g, r, 9 * s, mix(col::bg, col::hover, hover));
    icon(g, shape, r, std::round(18 * s), mix(col::muted, col::white, hover));
}

inline void field(Graphics& g, const RectF& r, const char* shape, bool focus, float s) {
    box(g, r, 10 * s, col::card, focus ? col::focus : col::card_line);
    icon(g, shape, RectF(r.X + 14 * s, r.Y, 16 * s, r.Height), std::round(16 * s), focus ? col::muted : col::faint);
}

inline void segment(Graphics& g, const RectF& cell, const std::wstring& label, const Type& f, bool on, float hover, float s) {
    if (on) box(g, cell, 7 * s, col::btn_hi, col::btn_line_hi);
    text(g, label, f, cell, on ? col::text : mix(col::muted, col::soft, hover), CENTER);
}

inline void dot(Graphics& g, float cx, float cy, uint32_t c, float s) {
    if (c == col::ok) {
        GraphicsPath p;
        const float halo = 8 * s;
        p.AddEllipse(cx - halo, cy - halo, 2 * halo, 2 * halo);
        PathGradientBrush glow(&p);
        Color out = C(c, 0);
        INT n = 1;
        glow.SetCenterColor(C(c, 90));
        glow.SetSurroundColors(&out, &n);
        g.FillPath(&glow, &p);
    }
    SolidBrush b(C(c));
    g.FillEllipse(&b, cx - 3.5f * s, cy - 3.5f * s, 7 * s, 7 * s);
}

inline void pill(Graphics& g, float right, float y, const std::wstring& label, const Type& f, uint32_t c, float s) {
    const float w = std::ceil(text_width(g, label, f) + 34 * s), h = std::round(24 * s);
    const RectF r(std::round(right - w), std::round(y), w, h);
    box(g, r, h / 2, col::tile, col::btn_line);
    dot(g, r.X + 14 * s, r.Y + h / 2, c, s);
    text(g, label, f, RectF(r.X + 24 * s, r.Y, w, h), col::soft);
}

inline void tile(Graphics& g, const RectF& r, const std::wstring& label, const Type& lf, const std::wstring& value, const Type& vf, float s) {
    box(g, r, 9 * s, col::tile, col::tile_line);
    text(g, label, lf, RectF(r.X + 14 * s, r.Y, r.Width - 28 * s, r.Height), col::muted);
    text(g, value, vf, RectF(r.X + 14 * s, r.Y, r.Width - 28 * s, r.Height), col::white, RIGHT);
}

inline void avatar(Graphics& g, const RectF& r, const std::wstring& name, const Type& f, float hover = 0) {
    box(g, r, r.Width / 2, mix(col::hover, col::btn_hi, hover), mix(col::btn_line, col::btn_line_hi, hover));
    std::wstring first = name.substr(0, !name.empty() && IS_HIGH_SURROGATE(name[0]) ? 2 : 1);
    if (first.size() == 1) CharUpperBuffW(&first[0], 1);
    text(g, first, f, r, col::soft, CENTER);
}

inline void logo(Graphics& g, const RectF& r, float rad) {
    static Bitmap* const img = [] {
        const Blob b = resource(L"HEX_LOGO");
        IStream* s = b.p ? SHCreateMemStream((const BYTE*)b.p, b.n) : nullptr;
        return s ? new Bitmap(s) : nullptr;
    }();
    if (!img) return;
    Bitmap scaled((INT)r.Width, (INT)r.Height, PixelFormat32bppPARGB);
    {
        Graphics m(&scaled);
        ImageAttributes edges;
        edges.SetWrapMode(WrapModeTileFlipXY);
        m.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        m.SetPixelOffsetMode(PixelOffsetModeHalf);
        m.DrawImage(img, RectF(0, 0, r.Width, r.Height), 0, 0, (REAL)img->GetWidth(), (REAL)img->GetHeight(), UnitPixel, &edges);
    }
    TextureBrush b(&scaled);
    b.TranslateTransform(r.X, r.Y);
    GraphicsPath p;
    round_path(p, r, rad);
    g.FillPath(&b, &p);
    stroke_round(g, r, rad, col::btn_line);
}

class PointerSprite {
public:
    PointerSprite() = default;
    PointerSprite(const PointerSprite&) = delete;
    PointerSprite& operator=(const PointerSprite&) = delete;
    ~PointerSprite() { release(); }

    bool update(const std::wstring& name, float s, bool arrow, bool active, POINT p, const RECT& area) {
        if (!dc_) dc_ = CreateCompatibleDC(nullptr);
        if (name != name_ || s != s_) {
            name_ = name;
            s_ = s;
            look_ = -1;
            font_ = Type(faces().medium, 12 * s);
            Graphics m(dc_);
            tag_w_ = std::ceil(text_width(m, name, font_) + 16 * s);
        }
        const float tag_h = std::round(22 * s);
        const bool left = p.x + 13 * s + tag_w_ > area.right, up = p.y + 17 * s + tag_h > area.bottom;
        const int look = (arrow ? 1 : 0) | (active ? 2 : 0) | (left ? 4 : 0) | (up ? 8 : 0);
        if (look == look_) return false;
        look_ = look;
        const float tx = std::round(left ? -tag_w_ - 3 * s : 13 * s), ty = std::round(up ? -tag_h - 3 * s : 17 * s);
        const float x0 = std::min(0.0f, tx) - 1, y0 = std::min(0.0f, ty) - 1;
        tip_ = {(LONG)std::ceil(-x0), (LONG)std::ceil(-y0)};
        size_ = {tip_.x + (LONG)std::ceil(std::max(14 * s, tx + tag_w_)) + 1, tip_.y + (LONG)std::ceil(std::max(20 * s, ty + tag_h)) + 1};
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), size_.cx, -size_.cy, 1, 32, BI_RGB};
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(dc_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) return false;
        HGDIOBJ old = SelectObject(dc_, bmp);
        if (bmp_) DeleteObject(bmp_); else stock_ = old;
        bmp_ = bmp;
        Bitmap img(size_.cx, size_.cy, size_.cx * 4, PixelFormat32bppPARGB, (BYTE*)bits);
        Graphics g(&img);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.SetTextRenderingHint(TextRenderingHintAntiAlias);
        g.TranslateTransform((float)tip_.x, (float)tip_.y);
        if (arrow) {
            const PointF shape[7] = {{0.5f, 0.5f}, {0.5f, 16.5f}, {4.4f, 12.9f}, {7.1f, 18.9f}, {9.6f, 17.8f}, {7.0f, 11.9f}, {12.2f, 11.9f}};
            PointF q[7];
            for (int i = 0; i < 7; i++) q[i] = PointF(shape[i].X * s, shape[i].Y * s);
            SolidBrush fill(C(col::ink));
            Pen edge(C(col::white), 1.4f * s);
            edge.SetLineJoin(LineJoinRound);
            g.FillPolygon(&fill, q, 7);
            g.DrawPolygon(&edge, q, 7);
        }
        const RectF tag(tx, ty, tag_w_, tag_h);
        box(g, tag, 6 * s, col::card, active ? col::focus : col::btn_line);
        text(g, name, font_, tag, active ? col::white : col::dim, CENTER);
        return true;
    }
    RECT at(POINT p) const { return {p.x - tip_.x, p.y - tip_.y, p.x - tip_.x + size_.cx, p.y - tip_.y + size_.cy}; }
    HDC dc() const { return dc_; }
    SIZE size() const { return size_; }

private:
    void release() {
        if (bmp_) { SelectObject(dc_, stock_); DeleteObject(bmp_); }
        if (dc_) DeleteDC(dc_);
    }
    HDC dc_ = nullptr;
    HBITMAP bmp_ = nullptr;
    HGDIOBJ stock_ = nullptr;
    Type font_;
    std::wstring name_;
    float s_ = 0, tag_w_ = 0;
    int look_ = -1;
    POINT tip_{0, 0};
    SIZE size_{0, 0};
};

struct Canvas {
    HDC dc, mem;
    HBITMAP bmp, old;
    int w, h;
    std::unique_ptr<Graphics> g;
    Canvas(HDC target, int W, int H) : dc(target), w(W), h(H) {
        mem = CreateCompatibleDC(dc);
        bmp = CreateCompatibleBitmap(dc, std::max(1, W), std::max(1, H));
        old = (HBITMAP)SelectObject(mem, bmp);
        g = std::make_unique<Graphics>(mem);
        g->SetSmoothingMode(SmoothingModeAntiAlias);
        g->SetPixelOffsetMode(PixelOffsetModeHalf);
        g->SetTextRenderingHint(TextRenderingHintAntiAlias);
    }
    ~Canvas() {
        g.reset();
        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }
};

}
}
#endif
