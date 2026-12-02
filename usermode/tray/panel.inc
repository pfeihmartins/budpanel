#include <cctype>
#include <cstdlib>
#include <algorithm>
#include <functional>
// ---------------------------------------------------------------- codec panel (left click)
//
// Windows 11 style flyout drawn with Direct2D/DirectWrite: follows the system theme and accent
// colour, rounded corners (DWM), Segoe UI Variable. Codec cards switch on one click; LDAC
// quality and headphone settings apply at once. Closes when it loses focus or on Esc.

#include <d2d1_1.h>
#include <dwrite_3.h>
#include <dwmapi.h>
#include <wincodec.h>
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")

#include "analyzer.inc"

namespace panel {

static ID2D1Factory *f2d;
static IDWriteFactory *fdw;
static IWICImagingFactory *fwic;
static ID2D1HwndRenderTarget *rt;
static ID2D1Bitmap *logo;
static float scale = 1.0f;
static POINT mouse{ -1, -1 };
static int anim = 0;        // spinner phase while switching
static DWORD shownAt = 0;   // slide-in start
static DWORD closedAt = 0;  // last close, see ShowPanel

static const float W = 360, H = 612;   // DIPs, layout (the window is kTop shorter)
static const float kTop = 22;           // the header is this much shorter than the layout assumes
static const float kHeaderEnd = 80;     // layout y below which nothing moves

struct Theme {
    bool dark;
    D2D1_COLOR_F bg, card, cardHover, border, text, sub, accent, onAccent, track;
};
static Theme th;

static D2D1_COLOR_F Rgb(uint32_t c, float a = 1.0f)
{
    return D2D1::ColorF(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, a);
}

static void LoadTheme()
{
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    th.dark = light == 0;
    // QCY brand yellow (the tray icon) instead of the Windows accent, dark text on it
    th.accent = usingBaseus ? Rgb(0xF8DE38) : Rgb(0xFFC20E);
    th.onAccent = Rgb(0x1B1B1B);
    if (th.dark) {
        th.bg = Rgb(0x202020); th.card = Rgb(0xFFFFFF, 0.06f); th.cardHover = Rgb(0xFFFFFF, 0.14f);
        th.border = Rgb(0xFFFFFF, 0.08f);
        th.text = Rgb(0xFFFFFF); th.sub = Rgb(0xC5C5C5); th.track = Rgb(0x9A9A9A);
    } else {
        th.bg = Rgb(0xF3F3F3); th.card = Rgb(0xFFFFFF, 0.70f); th.cardHover = Rgb(0xFFFFFF, 0.95f);
        th.border = Rgb(0x000000, 0.07f);
        th.text = Rgb(0x1B1B1B); th.sub = Rgb(0x5F5F5F); th.track = Rgb(0x8A8A8A);
    }
}

static winrt::com_ptr<IDWriteFontCollection1> uiFonts;

static void LoadUiFonts()
{
    winrt::com_ptr<IDWriteFactory5> factory;
    auto resource = FindResourceW(g_inst, MAKEINTRESOURCEW(41), RT_RCDATA);
    if (!resource || FAILED(fdw->QueryInterface(IID_PPV_ARGS(factory.put())))) return;
    auto data = LockResource(LoadResource(g_inst, resource));
    winrt::com_ptr<IDWriteInMemoryFontFileLoader> loader;
    winrt::com_ptr<IDWriteFontFile> file;
    winrt::com_ptr<IDWriteFontSetBuilder1> builder;
    winrt::com_ptr<IDWriteFontSet> fonts;
    if (!data || FAILED(factory->CreateInMemoryFontFileLoader(loader.put())) ||
        FAILED(factory->RegisterFontFileLoader(loader.get()))) return;
    if (FAILED(loader->CreateInMemoryFontFileReference(factory.get(), data, SizeofResource(g_inst, resource), nullptr, file.put())) ||
        FAILED(factory->CreateFontSetBuilder(builder.put())) || FAILED(builder->AddFontFile(file.get())) ||
        FAILED(builder->CreateFontSet(fonts.put())) ||
        FAILED(factory->CreateFontCollectionFromFontSet(fonts.get(), uiFonts.put())))
        factory->UnregisterFontFileLoader(loader.get());
}

static IDWriteTextFormat *Font(float size, DWRITE_FONT_WEIGHT w, const wchar_t *family = nullptr)
{
    IDWriteTextFormat *t = nullptr;
    auto collection = family ? nullptr : uiFonts.get();
    if (FAILED(fdw->CreateTextFormat(family ? family : collection ? L"Geist" : L"Segoe UI", collection, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"pt-br", &t)))
        fdw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"pt-br", &t);
    t->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return t;
}

static IDWriteTextFormat *fTitle, *fBody, *fSmall, *fCard, *fCardSub, *fSection;

#include "tabler-icons.inc"

static void Text(const std::wstring &s, IDWriteTextFormat *f, D2D1_RECT_F r, D2D1_COLOR_F c,
                 DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING)
{
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(c, &b);
    f->SetTextAlignment(a);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    rt->DrawTextW(s.c_str(), (UINT32)s.size(), f, r, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    b->Release();
}

static IDWriteTextFormat *fLogo, *fBadge, *fBadgeTight, *fBadgeLight, *fPill;

static void DrawPath(const std::function<void(ID2D1GeometrySink *)> &build, ID2D1Brush *b, bool fill, float stroke = 0)
{
    ID2D1PathGeometry *g = nullptr;
    ID2D1GeometrySink *s = nullptr;
    if (FAILED(f2d->CreatePathGeometry(&g)) || FAILED(g->Open(&s))) {
        if (g) g->Release();
        return;
    }
    build(s);
    s->Close();
    if (fill)
        rt->FillGeometry(g, b);
    else
        rt->DrawGeometry(g, b, stroke);
    s->Release();
    g->Release();
}

// Codec marks: the path data of the user's LDAC.svg, SBC.svg and AAC.svg (Downloads), verbatim.
static const float kLDACBox[2] = { 368.0f, 132.0f };
static const char *kLDACPaths[] = {
    "M316.052 0.224117C333.24 -0.0447 350.43 -0.0715862 367.618 0.142883L367.729 131.925L50.5604 131.887L0 131.866C0.658116 114.327 0.353019 95.3989 0.344837 77.7411C0.434846 51.961 0.347755 26.1802 0.0835738 0.401183C24.4608 -0.188463 50.4371 0.693379 75.0638 0.499948C155.199 -0.129436 235.979 1.47003 316.052 0.224117ZM6.27081 125.066L205.723 125.317L277.346 125.302C288.985 125.304 304.345 124.893 315.618 125.457L319.92 115.19C332.623 78.1888 331.257 43.263 315.854 7.29051L6.26321 7.23441C6.29302 46.1615 6.80326 86.2714 6.27081 125.066Z",
    "M98.3484 27.5693C112.603 27.1088 137.192 25.628 148.01 35.7583C163.519 50.2826 162.755 79.2547 149.012 94.9361C136.52 107.593 114.587 105.103 98.0976 104.941C98.024 79.1501 98.1076 53.3588 98.3484 27.5693ZM112.691 91.3018C122.014 91.1966 129.556 91.947 137.235 85.7402C150.808 70.1465 145.307 40.5117 121.198 40.8185C118.668 40.8506 116.254 40.9395 113.726 41.0967C113.503 41.338 113.234 41.6279 112.92 41.9656C112.568 56.3386 112.697 77.6804 112.691 91.3018Z",
    "M186.357 27.6002C192.497 27.3092 200.204 27.6306 206.473 27.7498C211.985 46.3777 219.901 65.0798 225.587 83.755C227.59 90.3317 229.986 98.5564 232.674 104.771C227.225 105.001 221.771 105.055 216.319 104.932C214.859 99.9004 212.398 91.5303 209.757 86.9277C209.044 85.6859 207.782 85.8501 206.469 85.7478C198.417 85.8676 190.363 85.8652 182.311 85.7396C179.807 92.0539 177.905 98.45 175.884 104.931C170.965 105.011 164.671 104.695 159.655 104.577C161.685 100.138 166.307 84.7964 168.259 79.0951L186.357 27.6002ZM185.319 72.6476C189.043 72.7505 193.137 72.9492 196.831 72.9182L206.761 72.9118C205.234 68.9689 196.929 43.7497 195.668 42.4495C192.027 52.4495 188.969 62.8159 185.319 72.6476Z",
    "M266.194 26.9954C274.274 26.0446 282.304 27.1661 289.969 29.7298C288.429 34.5451 287.723 37.1661 286.826 42.1252C258.112 32.0194 241.607 53.7673 251.91 80.8039C256.379 92.5343 273.543 93.6919 283.774 91.1148C284.974 90.8127 286.632 90.4726 287.868 90.8898L288.266 92.9714L290.265 102.263C264.93 111.479 236.982 102.152 233.241 73.0444C230.201 49.3873 241.582 29.8256 266.194 26.9954Z",
    "M42.292 27.4197L57.8974 27.3729C58.4199 48.1823 58.0798 70.4013 57.9915 91.3112C67.9416 91.2001 78.403 91.4736 88.3899 91.58C88.401 95.0086 88.7172 101.99 88.1509 105.028C72.9634 104.763 57.3626 105.048 42.0962 104.958C42.6035 98.4611 42.4042 87.4162 42.4229 80.6572L42.292 27.4197Z",
    nullptr };
static const float kSBCBox[2] = { 331.0f, 133.0f };
static const char *kSBCPaths[] = {
    "M0.482339 0.236219C12.1659 -0.331804 29.2676 0.302833 41.4831 0.304586L128.33 0.318033L261.204 0.30167C284.384 0.114667 307.564 0.146809 330.739 0.39751L330.452 74.1844C330.493 93.4335 330.873 113.47 330.417 132.659C314.186 132.115 295.051 132.608 278.627 132.652L193.358 132.644L57.7607 132.7C38.6835 132.587 19.6004 132.621 0.529071 132.801C-0.265812 89.8249 -0.0670654 43.2569 0.482339 0.236219ZM10.6171 121.466C23.5807 120.994 37.7717 121.363 50.8697 121.417L110.036 121.434L320.428 121.262L320.405 51.2782C320.411 38.8945 320.031 23.2961 320.803 11.0947L112.941 10.9959L47.6493 11.0234C37.6665 11.0631 19.9628 11.6627 10.6522 10.9182L10.6171 121.466Z",
    "M126.805 25.0784C130.884 24.899 136.25 24.5758 140.452 24.8365C159.214 25.9982 191.079 17.555 192.704 45.8171C193.177 54.0306 188.478 58.9547 183.335 64.4099C197.07 71.3746 197.596 84.1622 191.558 96.7189C183.691 108.505 171.166 108.882 158.261 108.881C147.822 108.879 137.226 109.121 126.805 108.509V25.0784ZM142.737 93.8507C152.025 94.0137 168.203 95.9013 174.936 90.4589C180.021 83.628 179.781 75.1761 170.611 72.9858C162.27 70.9936 151.306 71.9947 142.667 71.9017C142.615 79.2183 142.638 86.5354 142.737 93.8507ZM142.772 57.8087C150.862 57.8625 166.911 58.9149 173.381 55.2608C175.83 52.482 176.345 50.4805 176.07 46.6843C175.275 35.7096 150.651 39.0032 142.732 39.1545C142.65 45.3724 142.661 51.5908 142.772 57.8087Z",
    "M66.6859 22.2225C74.2782 21.5914 84.6 22.4674 91.187 26.5037C100.755 32.364 102.415 39.39 105.01 49.3076C99.0891 49.4169 93.1683 49.4532 87.2476 49.4169C86.7684 45.7552 86.7976 43.5514 83.8694 40.8387C77.9837 35.3806 62.2381 34.9265 57.0187 41.5131C55.6803 43.1967 55.0724 45.3432 55.3179 47.4785C55.5517 49.452 56.6212 52.1542 58.5091 53.1704C73.869 61.4307 105.577 57.3342 107.219 81.5061C108.569 101.304 91.9468 109.779 75.0964 111.142C61.7178 111.235 45.8787 107.017 39.7183 93.8612C38.6488 91.5687 36.7668 85.5232 37.6785 83.0314C40.5541 82.4242 49.8472 82.7526 53.2488 82.793C54.2307 86.4378 55.1017 89.4094 57.9714 91.9661C62.5595 96.0533 68.527 97.1127 74.4769 96.7352C79.2462 96.4331 84.6584 95.0978 87.9139 91.3665C89.4628 89.5859 90.2401 87.1583 90.0122 84.8208C88.7556 71.9222 55.7446 75.1498 46.5976 65.5226C42.4245 61.99 39.0812 57.0864 38.865 51.2174C38.1811 32.9659 50.2155 23.7139 66.6859 22.2225Z",
    "M246.399 22.7614C269.012 21.5389 281.526 29.5625 286.973 51.9409C281.918 52.3453 275.412 52.4207 270.24 52.6071C266.219 35.4998 244.71 32.0742 235.586 45.9089C225.119 61.7843 228.713 101.105 255.95 95.2334C261.894 93.9524 265.225 90.151 268.264 85.2726L270.439 79.6087C275.787 79.5438 281.561 79.7735 286.938 79.8839C283.046 96.0252 274.016 107.805 256.89 110.547C247.036 112.177 236.937 109.841 228.795 104.05C209.706 90.2159 208.882 54.8582 221.822 36.4874C227.76 28.0507 236.405 24.3053 246.399 22.7614Z",
    nullptr };
static const float kAACBox[2] = { 368.0f, 110.0f };
static const char *kAACPaths[] = {
    "M44.6615 0.322626C46.8066 -0.0510082 54.5127 -0.0337252 56.8357 0.0486267C81.5612 0.923489 104.781 8.51613 127.731 17.1245L127.539 24.014C123.165 22.9511 117.571 20.6727 113.008 19.1548C89.5942 11.5423 59.5125 5.05278 36.1714 15.7504C16.1584 24.9225 16.915 50.8786 25.5586 67.9097C34.2277 84.9316 47.9968 97.6931 62.7791 109.375C56.0014 109.487 49.2226 109.555 42.4443 109.58C40.8438 108.291 39.2524 106.989 37.6707 105.677C19.4464 90.5361 2.57293 70.5444 0.253511 46.0681C-2.52094 16.7874 17.8159 2.57968 44.6615 0.322626Z",
    "M105.82 42.0258C114.152 42.2388 119.848 42.6104 127.763 45.7296C127.906 66.7013 128.273 88.5409 127.644 109.427C121.181 109.487 114.7 109.602 108.243 109.372L101.613 104.841C87.0335 94.2831 63.8566 70.0163 79.2989 51.511C85.7701 43.7562 96.4693 42.4726 105.82 42.0258Z",
    "M74.142 22.6771C90.6407 21.0743 112.261 25.7003 127.465 32.0093C127.626 33.9619 127.574 36.4243 127.588 38.4221C109.397 33.6655 82.5848 27.4683 65.9345 40.2176C60.8397 44.1186 57.1922 52.18 56.6991 58.5683C55.7336 71.0624 62.852 80.7088 70.5205 89.7828C77.8596 97.29 85.0822 103.039 93.1223 109.739C89.3026 109.319 81.7525 109.51 77.6028 109.517C57.3168 93.0072 25.6259 64.6563 46.251 35.1774C52.225 26.6392 64.2481 23.7187 74.142 22.6771Z",
    "M163.482 93H153.707L181.98 16H191.605L219.879 93H210.104L187.094 28.1816H186.492L163.482 93ZM167.092 62.9219H206.494V71.1934H167.092V62.9219ZM235.031 93H225.255L253.529 16H263.154L291.427 93H281.652L258.642 28.1816H258.041L235.031 93ZM238.64 62.9219H278.042V71.1934H238.64V62.9219ZM361.763 40.0625H352.439C351.887 37.3805 350.922 35.0244 349.544 32.9941C348.19 30.9639 346.536 29.2594 344.581 27.8809C342.651 26.4772 340.508 25.4245 338.152 24.7227C335.796 24.0208 333.339 23.6699 330.783 23.6699C326.12 23.6699 321.897 24.848 318.112 27.2041C314.352 29.5602 311.357 33.0317 309.126 37.6187C306.921 42.2056 305.818 47.8327 305.818 54.5C305.818 61.1673 306.921 66.7944 309.126 71.3813C311.357 75.9683 314.352 79.4398 318.112 81.7959C321.897 84.152 326.12 85.3301 330.783 85.3301C333.339 85.3301 335.796 84.9792 338.152 84.2773C340.508 83.5755 342.651 82.5353 344.581 81.1567C346.536 79.7531 348.19 78.0361 349.544 76.0059C350.922 73.9505 351.887 71.5944 352.439 68.9375H361.763C361.061 72.8727 359.783 76.3944 357.928 79.5024C356.073 82.6105 353.767 85.2549 351.01 87.4355C348.253 89.5911 345.157 91.2329 341.724 92.3608C338.315 93.4888 334.668 94.0527 330.783 94.0527C324.216 94.0527 318.375 92.4486 313.262 89.2402C308.149 86.0319 304.126 81.4701 301.193 75.5547C298.261 69.6393 296.794 62.6211 296.794 54.5C296.794 46.3789 298.261 39.3607 301.193 33.4453C304.126 27.5299 308.149 22.9681 313.262 19.7598C318.375 16.5514 324.216 14.9473 330.783 14.9473C334.668 14.9473 338.315 15.5112 341.724 16.6392C345.157 17.7671 348.253 19.4214 351.01 21.602C353.767 23.7576 356.073 26.3895 357.928 29.4976C359.783 32.5806 361.061 36.1022 361.763 40.0625Z",
    nullptr };


// SVG path data -> D2D geometry. Handles what these files use: absolute M L H V C Z,
// numbers separated by spaces, commas or signs; filled nonzero, as SVG does.
static ID2D1PathGeometry *SvgGeometry(const char *const *paths)
{
    ID2D1PathGeometry *geo = nullptr;
    ID2D1GeometrySink *s = nullptr;
    if (FAILED(f2d->CreatePathGeometry(&geo)) || FAILED(geo->Open(&s))) {
        if (geo) geo->Release();
        return nullptr;
    }
    s->SetFillMode(D2D1_FILL_MODE_WINDING);
    for (const char *const *pp = paths; *pp; pp++) {
        const char *p = *pp;
        char cmd = 0;
        bool open = false;
        D2D1_POINT_2F cur{ 0, 0 };
        auto num = [&]() {
            while (*p == ' ' || *p == ',')
                p++;
            char *e;
            float v = strtof(p, &e);
            p = e;
            return v;
        };
        for (;;) {
            while (*p == ' ' || *p == ',')
                p++;
            if (!*p)
                break;
            if (isalpha((unsigned char)*p))
                cmd = *p++;
            switch (cmd) {
            case 'M': {
                if (open)
                    s->EndFigure(D2D1_FIGURE_END_OPEN);
                float x = num(), y = num();
                cur = D2D1::Point2F(x, y);
                s->BeginFigure(cur, D2D1_FIGURE_BEGIN_FILLED);
                open = true;
                cmd = 'L';   // further pairs after M are lines
                break;
            }
            case 'L': { float x = num(), y = num(); cur = D2D1::Point2F(x, y); s->AddLine(cur); break; }
            case 'H': cur.x = num(); s->AddLine(cur); break;
            case 'V': cur.y = num(); s->AddLine(cur); break;
            case 'C': {
                float x1 = num(), y1 = num(), x2 = num(), y2 = num(), x = num(), y = num();
                cur = D2D1::Point2F(x, y);
                s->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), cur));
                break;
            }
            case 'Z':
                if (open)
                    s->EndFigure(D2D1_FIGURE_END_CLOSED);
                open = false;
                break;
            default:
                p++;   // unknown: skip
                break;
            }
        }
        if (open)
            s->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    s->Close();
    s->Release();
    return geo;
}

// Codec badges from the SVGs above, height h, centred at (cx, cy)
static void CodecBadge(int codec, float cx, float cy, D2D1_COLOR_F c)
{
    static ID2D1PathGeometry *geo[3];
    const char *const *paths[3] = { kAACPaths, kSBCPaths, kLDACPaths };
    const float *box[3] = { kAACBox, kSBCBox, kLDACBox };
    const float hgt[3] = { 15.0f, 17.0f, 17.0f };   // AAC's mark is wider and lighter: a bit shorter
    if (!geo[codec])
        geo[codec] = SvgGeometry(paths[codec]);
    if (!geo[codec])
        return;
    float s = hgt[codec] / box[codec][1], w = box[codec][0] * s;
    D2D1_MATRIX_3X2_F old;
    rt->GetTransform(&old);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(cx - w / 2, cy - hgt[codec] / 2) * old);
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(c, &b);
    rt->FillGeometry(geo[codec], b);
    b->Release();
    rt->SetTransform(old);
}
// QCY wordmark, vector, in white: three tilted ovals, each over the next, with
// Q, C and Y upright inside. (x, y) = top-left of a ~80 x 34 box.
static void Logo(float x, float y)
{
    const float rx = 11.5f, ry = 17.0f, step = 22.0f, stroke = 3.6f;
    const wchar_t *letters[] = { L"Q", L"C", L"Y" };
    D2D1_MATRIX_3X2_F base;
    rt->GetTransform(&base);
    ID2D1SolidColorBrush *b;
    const auto white = D2D1::ColorF(D2D1::ColorF::White);
    rt->CreateSolidColorBrush(white, &b);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    for (int i = 0; i < 3; i++) {
        D2D1_POINT_2F c = D2D1::Point2F(x + rx + 6 + i * step, y + ry);
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(20, c) * base);
        D2D1_ELLIPSE e = D2D1::Ellipse(c, rx, ry);
        // hide the previous oval's line where this one overlaps it: erase to the backdrop
        b->SetColor(th.dark ? Rgb(0, 0) : Rgb(0x323232));
        ID2D1DeviceContext *dc = nullptr;   // the same target: copy blend writes transparency
        rt->QueryInterface(__uuidof(ID2D1DeviceContext), (void **)&dc);
        if (dc)
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
        rt->FillEllipse(e, b);
        if (dc) {
            dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
            dc->Release();
        }
        b->SetColor(white);
        rt->DrawEllipse(e, b, stroke);
        rt->SetTransform(base);
        D2D1_RECT_F r = D2D1::RectF(c.x - rx, c.y - ry, c.x + rx, c.y + ry);
        fLogo->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fLogo->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt->DrawTextW(letters[i], 1, fLogo, r, b);
    }
    b->Release();
}
static void Icon(const char *path, D2D1_RECT_F r, D2D1_COLOR_F color, bool big = false)
{
    static std::map<const char *, ID2D1PathGeometry *> cache;
    static ID2D1StrokeStyle *stroke = nullptr;
    if (!stroke) {
        auto style = D2D1::StrokeStyleProperties();
        style.startCap = style.endCap = D2D1_CAP_STYLE_ROUND;
        style.lineJoin = D2D1_LINE_JOIN_ROUND;
        if (FAILED(f2d->CreateStrokeStyle(style, nullptr, 0, &stroke))) return;
    }
    auto &geometry = cache[path];
    if (!geometry) {
        const char *paths[] = {path, nullptr};
        geometry = SvgGeometry(paths);
        if (!geometry) return;
    }
    ID2D1SolidColorBrush *brush;
    if (FAILED(rt->CreateSolidColorBrush(color, &brush))) return;
    float size = (std::min)({big ? 20.f : 17.f, r.right - r.left, r.bottom - r.top});
    D2D1_MATRIX_3X2_F old;
    rt->GetTransform(&old);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(size / 24, size / 24) *
        D2D1::Matrix3x2F::Translation((r.left + r.right - size) / 2, (r.top + r.bottom - size) / 2) * old);
    rt->DrawGeometry(geometry, brush, 1.9f, stroke);
    rt->SetTransform(old);
    brush->Release();
}

// drawn icons (no fitting glyph in Segoe Fluent Icons), 16 x 16 around (cx, cy)
enum DrawnIcon { kIconSpectrum = 1, kIconNoise };
static void DrawIcon(int which, float cx, float cy, D2D1_COLOR_F c)
{
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(c, &b);
    if (which == kIconSpectrum) {
        // five bars of a spectrum, rounded
        const float hs[] = { 5, 10, 14, 8, 11 };
        for (int i = 0; i < 5; i++) {
            float x = cx - 7 + i * 3.2f;
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, cy + 7 - hs[i], x + 1.8f, cy + 7), 0.9f, 0.9f), b);
        }
    } else if (which == kIconNoise) {
        // a sound wave fading out to the right: the noise around you
        DrawPath([&](ID2D1GeometrySink *g) {
            g->BeginFigure(D2D1::Point2F(cx - 8, cy), D2D1_FIGURE_BEGIN_HOLLOW);
            const float amp[] = { 2.5f, 6.5f, 4.5f, 6.0f, 2.0f };
            for (int i = 0; i < 5; i++) {
                float x0 = cx - 8 + i * 3.2f, sign = i % 2 ? 1.0f : -1.0f;
                g->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x0 + 0.8f, cy + sign * amp[i]),
                                                 D2D1::Point2F(x0 + 2.4f, cy + sign * amp[i]), D2D1::Point2F(x0 + 3.2f, cy)));
            }
            g->EndFigure(D2D1_FIGURE_END_OPEN);
        }, b, false, 1.3f);
    }
    b->Release();
}

// Section titles share the leading edge of their controls.
static void Section(const wchar_t *title, float y)
{
    Text(title, fSection, D2D1::RectF(16, y, W - 16, y + 20), th.text);
}

static void Round(D2D1_RECT_F r, float rad, D2D1_COLOR_F fill, const D2D1_COLOR_F *stroke = nullptr)
{
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(fill, &b);
    rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), b);
    if (stroke) {
        b->SetColor(*stroke);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), rad, rad), b, 1.0f);
    }
    b->Release();
}

static bool Hover(D2D1_RECT_F r)
{
    float x = mouse.x / scale, y = mouse.y / scale + (r.top >= kHeaderEnd ? kTop : 0);
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// ---- hit areas, rebuilt on every paint
enum Hit {
    hNone, hAac, hSbc, hLdac, hQ0, hQ1, hQ2, hQ3, hGame, hWear, hDual, hBt, hTabGeral, hTabSom, hTabKeys,
    hEq0, hEq1, hEq2, hEq3, hEq4, hEq5, hEq6, hEqCustom, hAncOn, hAncTrans, hAncOff,
    hScene0, hScene1, hScene2, hScene3, hScene4, hVocal, hBalReset, hSlIntensity, hSlTrans, hSlBalance,
    hSlCustom0, hSlCustom1, hSlCustom2, hSlCustom3, hSlCustom4, hSlCustom5, hSlCustom6, hSlCustom7, hSlCustom8, hSlCustom9,
    hCustBack, hCustZero, hCustApply, hSettings, hShortcutFirst, hShortcutLast = hShortcutFirst + shortcuts::CycleNoise, hStartup, hRefresh, hClose, hBaseus, hBaseusRefresh, hBaseusOff, hBaseusOn, hBaseusTrans, hModels, hQcyModel, hBaseusScenes, hBaseusHome, hBaseusSceneFirst, hBaseusSceneLast = hBaseusSceneFirst + 8, hBaseusExtras, hEpGame, hEpLdac, hEpSpatial, hEpSpatialLast = hEpSpatial + 3, hEpGesture, hEpGestureLast = hEpGesture + 7
};
static bool modal = false;   // a question box is up: losing focus must not close the panel
static bool demo = false;     // --show <page> demo: full batteries, for screenshots
static DWORD pinUntil = 0;   // --show (checks): stays open a few seconds without focus
static bool Ask(const wchar_t *q)
{
    modal = true;
    bool ok = MessageBoxW(g_panel, q, L"QCY MeloBuds Pro", MB_OKCANCEL | MB_ICONQUESTION) == IDOK;
    modal = false;
    return ok;
}
struct Area { D2D1_RECT_F r; Hit h; bool enabled; };
static std::vector<Area> areas;
static void AddArea(D2D1_RECT_F r, Hit h, bool en = true) { areas.push_back({ r, h, en }); }

static D2D1_COLOR_F Faint(D2D1_COLOR_F c, float a);

// ---- battery: vector earbuds (left / right, mirrored) and case, % coloured by level

static D2D1_COLOR_F LevelColor(int pct)
{
    return pct >= 50 ? Rgb(0x3CCB7F) : pct >= 20 ? Rgb(0xF2A93B) : Rgb(0xFF5F5F);
}

// one earbud as in the product shots: rounded head with the ear tip, long stem down the
// front. Box ~16 x 22 at (x, y); mirror = right bud.
static void BudIcon(float x, float y, bool mirror, D2D1_COLOR_F c)
{
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(c, &b);
    auto X = [&](float dx) { return mirror ? x + 16 - dx : x + dx; };
    // head
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(X(8.5f), y + 5.5f), 6.0f, 5.0f), b);
    // ear tip (silicone), slightly darker: drawn as an outline-free smaller ellipse to the side
    b->SetColor(D2D1::ColorF(c.r, c.g, c.b, c.a * 0.75f));
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(X(2.8f), y + 7.0f), 2.6f, 3.0f), b);
    // stem with the glossy strip
    b->SetColor(c);
    float sx = mirror ? x + 16 - 13.5f : x + 9.5f;
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx, y + 4, sx + 4.2f, y + 21.5f), 2.1f, 2.1f), b);
    b->SetColor(th.bg);
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(sx + 1.6f, y + 7, sx + 2.6f, y + 19), 0.5f, 0.5f), b);
    b->Release();
}

// the charging case: shallow bowl with the lid line and the front LED. Box ~22 x 16.
static void CaseIcon(float x, float y, D2D1_COLOR_F c)
{
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(c, &b);
    DrawPath([&](ID2D1GeometrySink *g) {
        g->BeginFigure(D2D1::Point2F(x + 1, y + 4), D2D1_FIGURE_BEGIN_FILLED);
        g->AddLine(D2D1::Point2F(x + 21, y + 4));
        g->AddArc(D2D1::ArcSegment(D2D1::Point2F(x + 1, y + 4), D2D1::SizeF(10, 11.5f), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                   D2D1_ARC_SIZE_SMALL));
        g->EndFigure(D2D1_FIGURE_END_CLOSED);
    }, b, true);
    // lid (closed), separated by a thin gap
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 2, y, x + 20, y + 3), 1.5f, 1.5f), b);
    b->SetColor(th.bg);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 11, y + 10.5f), 1.1f, 1.1f), b);
    b->Release();
}

// iOS-style battery: rounded body filled to the level, the number inside, nub on the right.
// Level colour as iOS: green when charging, red at 20% or less, otherwise light.
static void BatteryPill(float x, float y, int pct, bool chg)
{
    const float w = 25, h = 12, r = 3.5f;
    D2D1_RECT_F body = D2D1::RectF(x, y, x + w, y + h);
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(D2D1::ColorF(th.text.r, th.text.g, th.text.b, 0.28f), &b);
    rt->FillRoundedRectangle(D2D1::RoundedRect(body, r, r), b);   // empty part
    D2D1_COLOR_F fill = chg ? Rgb(0x34C759) : pct <= 20 ? Rgb(0xFF453A) : th.sub;
    float edge = x + w * (pct < 0 ? 0 : pct) / 100.0f;
    if (pct > 0) {
        rt->PushAxisAlignedClip(D2D1::RectF(x - 1, y - 1, edge, y + h + 1), D2D1_ANTIALIAS_MODE_ALIASED);
        b->SetColor(fill);
        rt->FillRoundedRectangle(D2D1::RoundedRect(body, r, r), b);
        rt->PopAxisAlignedClip();
    }
    // nub
    b->SetColor(D2D1::ColorF(th.text.r, th.text.g, th.text.b, 0.4f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + w + 1.2f, y + 4, x + w + 3, y + h - 4), 1, 1), b);
    b->Release();
    // number: dark over a filled body, light over an empty one
    // the number changes colour exactly where the fill ends: dark over the fill, light outside
    std::wstring v = pct >= 0 ? std::to_wstring(pct) : L"\u2014";
    D2D1_RECT_F tr = D2D1::RectF(x, y - 0.5f, x + w, y + h);
    rt->PushAxisAlignedClip(D2D1::RectF(edge, y - 2, x + w + 1, y + h + 2), D2D1_ANTIALIAS_MODE_ALIASED);
    Text(v, fPill, tr, th.text, DWRITE_TEXT_ALIGNMENT_CENTER);
    rt->PopAxisAlignedClip();
    rt->PushAxisAlignedClip(D2D1::RectF(x - 1, y - 2, edge, y + h + 2), D2D1_ANTIALIAS_MODE_ALIASED);
    Text(v, fPill, tr, th.dark || chg || pct <= 20 ? Rgb(0x111111) : Rgb(0xFFFFFF), DWRITE_TEXT_ALIGNMENT_CENTER);
    rt->PopAxisAlignedClip();
    if (chg)
        Icon(ico::Bolt, D2D1::RectF(x + w + 4, y, x + w + 16, y + h), Rgb(0x34C759));
}

// kind: 0 left, 1 right, 2 case. Unknown (0 / out of range) = not connected or not visible:
// the icon is dimmed and the battery replaced by "—".
// compact form for the header: the side, Windows' own battery glyph at the level and the
// number, in the secondary colour; red at 20% or less, green with a bolt while charging.
// The case (kind 2) is a small outline instead of the side letter. cy = the line's centre.
static void BatteryMini(float x, float cy, int kind, int pct, bool chg, bool zeroValid = false)
{
    bool known = (pct > 0 || (zeroValid && pct == 0)) && pct <= 100;
    float tx = x;
    if (kind == 2) {
        D2D1_MATRIX_3X2_F old;
        rt->GetTransform(&old);
        rt->SetTransform(D2D1::Matrix3x2F::Scale(0.55f, 0.55f, D2D1::Point2F(x, cy - 4.5f)) * old);
        CaseIcon(x, cy - 4.5f, Faint(th.sub, 0.8f));
        rt->SetTransform(old);
    } else {
        Text(kind == 0 ? L"E" : L"D", fPill, D2D1::RectF(x, cy - 6.5f, x + 10, cy + 6), Faint(th.sub, 0.85f), DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    BatteryPill(tx + 12, cy - 6, known ? pct : -1, known && chg);
}

static void BatteryItem(float x, float y, int kind, int pct, bool chg)
{
    bool known = pct > 0 && pct <= 100;
    D2D1_COLOR_F ic = known ? th.text : D2D1::ColorF(th.sub.r, th.sub.g, th.sub.b, 0.45f);
    if (kind == 2)
        CaseIcon(x, y + 3, ic);
    else
        BudIcon(x, y, kind == 1, ic);
    float tx = x + (kind == 2 ? 27 : 21);
    const wchar_t *side = kind == 0 ? L"E" : kind == 1 ? L"D" : L"";
    if (*side) {
        Text(side, fSection, D2D1::RectF(tx, y + 3, tx + 12, y + 19), known ? th.text : th.sub);
        tx += 13;
    }
    if (known)
        BatteryPill(tx, y + 5, pct, chg);
    else
        Text(L"—", fSection, D2D1::RectF(tx, y + 3, tx + 30, y + 19), th.sub);
}

// ---- Hi-Res Audio Wireless mark, vector: gold field with "Hi·Res", black band with "AUDIO"
// in gold, "WIRELESS" in white at the foot. (x, y) top-left, w wide, ~1.25 w tall.
static IDWriteTextFormat *HiResFont(float size, DWRITE_FONT_WEIGHT wgt)
{
    IDWriteTextFormat *f = nullptr;
    fdw->CreateTextFormat(L"Arial", nullptr, wgt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_CONDENSED, size, L"en-us", &f);
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return f;
}

static void HiResBadge(float x, float y, float w)
{
    float h = w * 1.25f, s = w / 100.0f;   // the artwork is laid out on a 100 x 125 grid
    ID2D1GradientStopCollection *stops = nullptr;
    D2D1_GRADIENT_STOP gs[] = { { 0.0f, Rgb(0xF6D365) }, { 0.55f, Rgb(0xE8B419) }, { 1.0f, Rgb(0xC99400) } };
    rt->CreateGradientStopCollection(gs, 3, &stops);
    ID2D1LinearGradientBrush *gold = nullptr;
    rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(x, y), D2D1::Point2F(x + w * 0.3f, y + h * 0.6f)),
                                  stops, &gold);
    ID2D1SolidColorBrush *k;
    rt->CreateSolidColorBrush(Rgb(0x0A0A0A), &k);
    rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), k);
    // gold field: top 58 units, its lower edge a shallow curve bowing down
    DrawPath([&](ID2D1GeometrySink *g) {
        g->BeginFigure(D2D1::Point2F(x, y), D2D1_FIGURE_BEGIN_FILLED);
        g->AddLine(D2D1::Point2F(x + w, y));
        g->AddLine(D2D1::Point2F(x + w, y + 50 * s));
        g->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(x + w * 0.5f, y + 38 * s), D2D1::Point2F(x, y + 50 * s)));
        g->EndFigure(D2D1_FIGURE_END_CLOSED);
    }, gold, true);
    // thin gold frame around the band
    rt->DrawRectangle(D2D1::RectF(x + 1.5f * s, y + 1.5f * s, x + w - 1.5f * s, y + 99 * s), gold, 3 * s);
    IDWriteTextFormat *f1 = HiResFont(30 * s, DWRITE_FONT_WEIGHT_NORMAL), *f2 = HiResFont(22 * s, DWRITE_FONT_WEIGHT_BOLD),
                      *f3 = HiResFont(19 * s, DWRITE_FONT_WEIGHT_BOLD);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->DrawTextW(L"Hi·Res", 6, f1, D2D1::RectF(x, y + 4 * s, x + w, y + 40 * s), k);
    rt->DrawTextW(L"AUDIO", 5, f2, D2D1::RectF(x, y + 56 * s, x + w, y + 92 * s), gold);
    k->SetColor(Rgb(0xFFFFFF));
    rt->DrawTextW(L"WIRELESS", 8, f3, D2D1::RectF(x, y + 100 * s, x + w, y + 124 * s), k);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    f1->Release();
    f2->Release();
    f3->Release();
    k->Release();
    gold->Release();
    stops->Release();
}
static void Toggle(float y, const wchar_t *label, bool on, Hit h, bool enabled, const char *glyph = nullptr)
{
    D2D1_RECT_F row = D2D1::RectF(16, y, W - 16, y + 40);
    bool hv = enabled && Hover(row);
    Round(row, 6, hv ? th.cardHover : th.card, &th.border);
    D2D1_COLOR_F txt = enabled ? th.text : th.sub;
    if (glyph) {
        Icon(glyph, D2D1::RectF(26, y, 50, y + 40), txt);
        Text(label, fBody, D2D1::RectF(58, y, W - 90, y + 40), txt);
    } else {
        Text(label, fBody, D2D1::RectF(30, y, W - 90, y + 40), txt);
    }
    // Windows 11 toggle switch: 40 x 20 pill
    float sx = W - 30 - 40, sy = y + 10;
    D2D1_RECT_F pill = D2D1::RectF(sx, sy, sx + 40, sy + 20);
    if (on && enabled) {
        Round(pill, 10, th.accent);
        ID2D1SolidColorBrush *b;
        rt->CreateSolidColorBrush(th.onAccent, &b);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx + 30, sy + 10), 6, 6), b);
        b->Release();
    } else {
        Round(pill, 10, th.card, &(enabled ? th.track : th.border));
        ID2D1SolidColorBrush *b;
        rt->CreateSolidColorBrush(enabled ? th.track : th.border, &b);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx + 10, sy + 10), 5, 5), b);
        b->Release();
    }
    AddArea(row, h, enabled);
}

static float TextWidth(const std::wstring &s, IDWriteTextFormat *f)
{
    IDWriteTextLayout *l = nullptr;
    if (FAILED(fdw->CreateTextLayout(s.c_str(), (UINT32)s.size(), f, 1000, 100, &l)))
        return 0;
    DWRITE_TEXT_METRICS m{};
    l->GetMetrics(&m);
    l->Release();
    return m.widthIncludingTrailingWhitespace;
}

// a color, fainter: icons that support a label without competing with it
static D2D1_COLOR_F Faint(D2D1_COLOR_F c, float a)
{
    c.a *= a;
    return c;
}

static void Segmented(float y, const std::vector<std::wstring> &labels, int sel, Hit first, bool enabled,
                      const std::vector<const char *> &icons = {})
{
    float x0 = 16, w = (W - 32) / labels.size();
    Round(D2D1::RectF(x0, y, W - 16, y + 34), 6, th.card, &th.border);
    for (size_t i = 0; i < labels.size(); i++) {
        D2D1_RECT_F r = D2D1::RectF(x0 + i * w + 3, y + 3, x0 + (i + 1) * w - 3, y + 31);
        bool isSel = (int)i == sel;
        if (isSel)
            Round(r, 4, enabled ? th.accent : th.border);
        else if (enabled && Hover(r))
            Round(r, 4, th.cardHover);
        D2D1_COLOR_F c = isSel && enabled ? th.onAccent : enabled ? th.text : th.sub;
        if (i < icons.size() && icons[i]) {
            // icon + label, centred together
            float tw = TextWidth(labels[i], fSmall), iw = 16, gap = 5;
            float x = (r.left + r.right - (iw + gap + tw)) / 2;
            Icon(icons[i], D2D1::RectF(x, r.top, x + iw, r.bottom), c);
            Text(labels[i], fSmall, D2D1::RectF(x + iw + gap, r.top, r.right, r.bottom), c);
        } else {
            Text(labels[i], fSmall, r, c, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        AddArea(r, (Hit)(first + i), enabled);
    }
}

// ---- "Som" tab data: the QCY app's presets (controlpan_ht08.json) and noise scenes

struct Band { uint16_t hz; float db, q; uint8_t type; };
struct Preset { uint8_t id; const wchar_t *name; Band b[6]; };
static const Preset kPresets[] = {
    { 10, L"Som espacial", { { 30, 0, .7f, 4 }, { 220, -8, 1, 0 }, { 900, -2, 1.5f, 0 }, { 2800, 4, 1, 0 }, { 12000, 3, .8f, 0 }, { 5300, -3, 2, 0 } } },
    { 1, L"Predefinido", { { 30, 0, .7f, 4 }, { 220, -8, 1, 0 }, { 900, -2, 1.5f, 0 }, { 2800, 4, 1, 0 }, { 12000, 3, .8f, 0 }, { 5300, -3, 2, 0 } } },
    { 2, L"Popular", { { 30, 0, .4f, 4 }, { 220, -8, 1, 0 }, { 2800, 3.5f, 1, 0 }, { 12000, 3, .8f, 0 }, { 5300, -3, 2, 0 }, { 60, -3, .5f, 0 } } },
    { 3, L"Bass pesado", { { 30, 0, .7f, 4 }, { 220, -8, 1, 0 }, { 2800, 1, 1, 0 }, { 12000, 8, .8f, 0 }, { 5300, -5, 2, 0 }, { 60, 5, .6f, 0 } } },
    { 4, L"Rock", { { 30, 0, .7f, 4 }, { 220, -10, 1, 0 }, { 2800, 2, 1, 0 }, { 12000, 3, .8f, 0 }, { 5300, -1, 2, 0 }, { 60, 3, .6f, 0 } } },
    { 5, L"Suave", { { 30, 0, .4f, 4 }, { 220, -8, 1, 0 }, { 2800, 1, 1, 0 }, { 12000, 1, .8f, 0 }, { 5300, -3, 2, 0 }, { 60, -2, .5f, 0 } } },
    { 6, L"Clássico", { { 30, 0, .7f, 4 }, { 220, -5, 1, 0 }, { 2800, 1, 1, 0 }, { 12000, 1, .8f, 0 }, { 5300, -5, 2, 0 }, { 60, 2, .6f, 0 } } },
};
static const uint8_t kCustomEq = 255;
static const uint16_t kCustomHz[10] = { 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };
static const wchar_t *kCustomLabel[10] = { L"31", L"62", L"125", L"250", L"500", L"1k", L"2k", L"4k", L"8k", L"16k" };

// cmd 34 frame: index, master gain, 20 bands of 7 bytes (unused ones padded as the app does)
static std::vector<uint8_t> EqFrame(uint8_t idx, const std::vector<Band> &bands)
{
    std::vector<uint8_t> f{ 0xFF, 0, kEq, (uint8_t)(3 + 20 * 7), idx, 0, 0 };
    for (size_t i = 0; i < 20; i++) {
        if (i < bands.size()) {
            int16_t g = (int16_t)lroundf(bands[i].db * 100);
            uint16_t q = (uint16_t)lroundf(bands[i].q * 100);
            uint8_t b[7] = { (uint8_t)bands[i].hz, (uint8_t)(bands[i].hz >> 8), (uint8_t)g, (uint8_t)((uint16_t)g >> 8),
                             (uint8_t)q, (uint8_t)(q >> 8), bands[i].type };
            f.insert(f.end(), b, b + 7);
        } else {
            uint8_t pad[7] = { 0, 0, 0, 0, 0, 0, 0xFF };
            f.insert(f.end(), pad, pad + 7);
        }
    }
    f[1] = (uint8_t)(f.size() - 2);
    return f;
}

// custom gains (whole dB, -8..8) kept in HKCU
static void LoadCustom(int g[10])
{
    int8_t v[10] = {};
    DWORD n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\QCY MeloBuds", L"CustomEq", RRF_RT_REG_BINARY, nullptr, v, &n);
    for (int i = 0; i < 10; i++)
        g[i] = v[i];
}
static void SaveCustom(const int g[10])
{
    int8_t v[10];
    for (int i = 0; i < 10; i++)
        v[i] = (int8_t)g[i];
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\QCY MeloBuds", L"CustomEq", REG_BINARY, v, sizeof v);
}

static int tab = 0;
static int editingShortcut = -1;
static const wchar_t *shortcutMessage = nullptr;
static void FinishShortcut(DWORD chord)
{
    shortcutMessage = shortcuts::Save(editingShortcut, chord);
    if (!shortcutMessage) editingShortcut = -1;
    InvalidateRect(g_panel, nullptr, FALSE);
}
static bool pulsing = false;   // the status dot is animating: repaint often
static unsigned LinkRate();


static std::wstring RateText(unsigned hz)
{
    wchar_t b[32];
    if (hz % 1000)
        swprintf_s(b, L"%u,%u kHz", hz / 1000, (hz % 1000) / 100);
    else
        swprintf_s(b, L"%u kHz", hz / 1000);
    return b;
}

// PKEY_AudioEngine_DeviceFormat (defined here: the SDK only emits it with initguid)
static const PROPERTYKEY kDeviceFormat = { { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0 };

// sample rate Windows runs the headphones' endpoint at (its device format), checked every 5 s
static unsigned WindowsRate()
{
    static DWORD last = 0;
    static unsigned hz = 0;
    if (last && GetTickCount() - last < 5000)
        return hz;
    last = GetTickCount();
    hz = 0;
    std::wstring id = EndpointId(L"MeloBuds");
    com_ptr<IMMDeviceEnumerator> en;
    com_ptr<IMMDevice> d;
    com_ptr<IPropertyStore> ps;
    if (id.empty() || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put()))) ||
        FAILED(en->GetDevice(id.c_str(), d.put())) || FAILED(d->OpenPropertyStore(STGM_READ, ps.put())))
        return 0;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(ps->GetValue(kDeviceFormat, &v)) && v.vt == VT_BLOB && v.blob.cbSize >= sizeof(WAVEFORMATEX))
        hz = ((WAVEFORMATEX *)v.blob.pBlobData)->nSamplesPerSec;
    PropVariantClear(&v);
    return hz;
}

// LDAC: the rate in the service's live status
static unsigned LinkRate()
{
    std::string j = ReadFileA(ProgramData() + L"\\status\\" + HeadphonesAddrText(g_addr, L'-') + L".json");
    return (unsigned)atoi(JsonField(j, "sampleRate").c_str());
}

// headphones' own audio endpoint active = connected to Windows (checked at most every 1.5 s)
static bool AudioConnected()
{
    static DWORD last = 0;
    static bool conn = false;
    if (!last || GetTickCount() - last > 1500) {
        last = GetTickCount();
        conn = !EndpointId(L"MeloBuds").empty();
    }
    return conn;
}          // 0 Geral, 1 Som, 2 custom EQ editor
static int custom[10];
static bool customLoaded = false;

// ---- sliders: drawn every paint, dragged with the mouse, committed on release
struct Slider { D2D1_RECT_F r; int lo, hi, val; Hit h; bool vertical, enabled; };
static std::vector<Slider> sliders;
static Hit dragging = hNone;
static int dragVal = 0;

static int SliderValueAt(const Slider &s, float x, float y)
{
    float t = s.vertical ? (s.r.bottom - y) / (s.r.bottom - s.r.top) : (x - s.r.left) / (s.r.right - s.r.left);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return s.lo + (int)lroundf(t * (s.hi - s.lo));
}

static void DrawSlider(D2D1_RECT_F r, int lo, int hi, int val, Hit h, bool vertical, bool enabled)
{
    if (dragging == h)
        val = dragVal;
    float t = hi > lo ? (float)(val - lo) / (hi - lo) : 0;
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(enabled ? th.track : th.border, &b);
    D2D1_POINT_2F knob;
    if (vertical) {
        float cx = (r.left + r.right) / 2;
        Round(D2D1::RectF(cx - 2, r.top, cx + 2, r.bottom), 2, enabled ? th.border : th.card);
        knob = D2D1::Point2F(cx, r.bottom - t * (r.bottom - r.top));
        Round(D2D1::RectF(cx - 2, knob.y, cx + 2, r.bottom), 2, enabled ? th.accent : th.border);
    } else {
        float cy = (r.top + r.bottom) / 2;
        Round(D2D1::RectF(r.left, cy - 2, r.right, cy + 2), 2, enabled ? th.border : th.card);
        knob = D2D1::Point2F(r.left + t * (r.right - r.left), cy);
        Round(D2D1::RectF(r.left, cy - 2, knob.x, cy + 2), 2, enabled ? th.accent : th.border);
    }
    b->SetColor(th.card);
    rt->FillEllipse(D2D1::Ellipse(knob, 9, 9), b);
    b->SetColor(enabled ? th.accent : th.border);
    rt->FillEllipse(D2D1::Ellipse(knob, dragging == h ? 7.0f : 5.5f, dragging == h ? 7.0f : 5.5f), b);
    b->Release();
    // generous hit area around the track
    D2D1_RECT_F hit = vertical ? D2D1::RectF(r.left - 10, r.top - 10, r.right + 10, r.bottom + 10)
                               : D2D1::RectF(r.left - 10, r.top - 8, r.right + 10, r.bottom + 8);
    sliders.push_back({ hit, lo, hi, val, h, vertical, enabled });
    sliders.back().r = r;   // value mapping uses the track itself
    AddArea(hit, h, enabled);
}

// a small selectable chip (scene / option)
static void Chip(D2D1_RECT_F r, const wchar_t *label, bool sel, Hit h, bool enabled)
{
    if (sel)
        Round(r, 6, enabled ? th.accent : th.border);
    else
        Round(r, 6, enabled && Hover(r) ? th.cardHover : th.card, &th.border);
    Text(label, fCardSub, r, sel && enabled ? th.onAccent : enabled ? th.text : th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
    AddArea(r, h, enabled);
}

// a chip with a small, low-contrast icon over its label
static void IconChip(D2D1_RECT_F r, const char *icon, const wchar_t *label, bool sel, Hit h, bool enabled)
{
    if (sel)
        Round(r, 6, enabled ? th.accent : th.border);
    else
        Round(r, 6, enabled && Hover(r) ? th.cardHover : th.card, &th.border);
    D2D1_COLOR_F c = sel && enabled ? th.onAccent : enabled ? th.text : th.sub;
    D2D1_COLOR_F ic = Faint(c, sel ? 0.9f : 0.78f);
    Icon(icon, D2D1::RectF(r.left, r.top + 3, r.right, r.top + 21), ic);
    Text(label, fCardSub, D2D1::RectF(r.left, r.top + 20, r.right, r.bottom - 3), c, DWRITE_TEXT_ALIGNMENT_CENTER);
    AddArea(r, h, enabled);
}

// ---- page changes: a sliding pill under the tabs and the new page sliding/fading in
static DWORD animT0 = 0;          // start of the current transition, 0 = none
static int animDir = 1;           // +1 the new page comes from the right, -1 from the left
static float indFrom = 0, indTo = 0;
static const float kAnimMs = 240;

static int TabIndex(int t) { return (t == 0 || t == 5) ? 0 : (t == 3 || t == 6 || t == 10) ? -1 : (t == 4 || t == 8 || t == 9) ? 2 : 1; }
static float Ease(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return 1 - (1 - t) * (1 - t) * (1 - t); }   // ease-out cubic
static float AnimProgress() { return animT0 ? Ease((GetTickCount() - animT0) / kAnimMs) : 1.0f; }
static float IndicatorPos()
{
    if (!animT0)   // at rest: under the current page (opened straight on a page too)
        return TabIndex(tab) < 0 ? indTo : (float)TabIndex(tab);
    return indFrom + (indTo - indFrom) * AnimProgress();
}

static void SetTab(int t)
{
    if (t == tab)
        return;
    int oi = TabIndex(tab), ni = TabIndex(t);
    indFrom = oi < 0 ? (float)(ni < 0 ? 0 : ni) : (animT0 ? IndicatorPos() : (float)oi);
    indTo = (float)(ni < 0 ? (oi < 0 ? 0 : oi) : ni);
    animDir = t > tab ? 1 : -1;
    animT0 = GetTickCount();
    editingShortcut = -1;
    shortcutMessage = nullptr;
    tab = t;
    if (g_panel)
        SetTimer(g_panel, 2, 15, nullptr);
}

static void Tabs(float y)
{
    const wchar_t *names[] = { L"Geral", L"Som", L"Atalhos" };
    D2D1_RECT_F bar = D2D1::RectF(16, y, W - 16, y + 32);
    Round(bar, 7, th.card);
    float segment = (W - 32) / _countof(names);
    float pos = IndicatorPos();
    bool pill = (TabIndex(tab) >= 0) || (animT0 && AnimProgress() < 1);
    if (pill) {
        float x = 16 + pos * segment;
        Round(D2D1::RectF(x + 3, y + 3, x + segment - 3, y + 29), 5, th.cardHover);
        Round(D2D1::RectF(x + segment / 2 - 8, y + 28, x + segment / 2 + 8, y + 30), 1, th.accent);
    }
    for (int i = 0; i < _countof(names); i++) {
        D2D1_RECT_F r = D2D1::RectF(16 + i * segment, y, 16 + (i + 1) * segment, y + 32);
        float closeness = pill ? 1 - fabsf(pos - i) : 0;   // 1 under the pill
        bool on = closeness > 0.5f;
        D2D1_COLOR_F c = on || Hover(r) ? th.text : th.sub;
        if (!on && Hover(r))
            Round(D2D1::RectF(r.left + 3, y + 3, r.right - 3, y + 29), 6, th.cardHover);
        Text(names[i], on ? fSection : fBody, r, c, DWRITE_TEXT_ALIGNMENT_CENTER);
        AddArea(r, (Hit)(hTabGeral + i));
    }
}
// live spectrum card at (y), height h: what is playing vs each codec's frequency limit
static void Spectrum(float y, float h, const Codec *codec = nullptr)
{
    using namespace analyzer;
    Update();
    D2D1_RECT_F card = D2D1::RectF(16, y, W - 16, y + h);
    Round(card, 8, th.card, &th.border);
    float x0 = 26, x1 = W - 26, top = y + 10, bottom = y + h - 34;
    auto X = [&](float hz) { return x0 + (x1 - x0) * logf(hz / F0) / logf(F1 / F0); };
    auto Y = [&](float db) { float t = (db + 90) / 90; t = t < 0 ? 0 : t > 1 ? 1 : t; return bottom - t * (bottom - top); };
    unsigned sr;
    {
        std::lock_guard<std::mutex> lk(m);
        sr = rate;
    }
    bool playing = GetTickCount() - lastAudio < 1200;
    ID2D1SolidColorBrush *b;
    rt->CreateSolidColorBrush(th.border, &b);
    // zones: up to 24 kHz every codec here (48 kHz streams); 24..48 kHz only LDAC at 96 kHz
    float x24 = X(24000);
    if (codec) {
        b->SetColor(D2D1::ColorF(th.accent.r, th.accent.g, th.accent.b, *codec == Codec::Ldac ? 0.10f : 0.05f));
        rt->FillRectangle(D2D1::RectF(x24, top, x1, bottom), b);
    }
    // grid: 100 Hz, 1 kHz, 10 kHz
    b->SetColor(D2D1::ColorF(th.text.r, th.text.g, th.text.b, 0.08f));
    for (float hz : { 100.0f, 1000.0f, 10000.0f })
        rt->DrawLine(D2D1::Point2F(X(hz), top), D2D1::Point2F(X(hz), bottom), b, 1);
    // bars
    float bw = (x1 - x0) / BARS;
    for (int i = 0; i < BARS; i++) {
        float db = bars[i];
        if (db <= -89)
            continue;
        float yb = Y(db);
        D2D1_COLOR_F c = th.accent;
        c.a = 0.45f + 0.55f * ((db + 90) / 90);
        b->SetColor(c);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x0 + i * bw + 0.6f, yb, x0 + (i + 1) * bw - 0.6f, bottom), 1, 1), b);
    }
    // limit lines
    if (codec) {
        ID2D1StrokeStyle *dash = nullptr;
        float dashes[] = { 3, 3 };
        f2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                           D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_CUSTOM, 0),
                               dashes, 2, &dash);
        b->SetColor(D2D1::ColorF(th.text.r, th.text.g, th.text.b, 0.55f));
        rt->DrawLine(D2D1::Point2F(x24, top), D2D1::Point2F(x24, bottom), b, 1, dash);
        if (dash)
            dash->Release();
    }
    // what is actually there: the top of the music's content
    if (playing && topHz > 1000) {
        b->SetColor(Rgb(0x3CCB7F));
        float xt = X(topHz);
        rt->DrawLine(D2D1::Point2F(xt, top), D2D1::Point2F(xt, bottom), b, 1.5f);
    }
    b->Release();
    // axis labels
    struct L { float hz; const wchar_t *t; } labels[] = { { 100, L"100" }, { 1000, L"1k" }, { 10000, L"10k" }, { 24000, L"24k" }, { 48000, L"48k" } };
    for (auto &l : labels) {
        float x = X(l.hz);
        Text(l.t, fCardSub, D2D1::RectF(x - 16, bottom + 1, x + 16, bottom + 13), th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    if (codec) {
        Text(L"AAC · SBC", fCardSub, D2D1::RectF(x24 - 70, top, x24 - 4, top + 12), th.sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
        Text(L"LDAC", fCardSub, D2D1::RectF(x24 + 2, top, x1 + 6, top + 12), *codec == Codec::Ldac ? th.accent : th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
    // readout
    std::wstring line;
    if (!sr)
        line = L"Sem acesso ao som do Windows";
    else if (!playing)
        line = L"Toque algo para medir";
    else {
        wchar_t buf[160];
        swprintf_s(buf, L"Música até %.1f kHz · Windows mixa em %.1f kHz", topHz / 1000, sr / 1000.0f);
        line = buf;
        for (auto &ch : line)
            if (ch == L'.')
                ch = L',';
    }
    Text(line, fSmall, D2D1::RectF(26, y + h - 20, W - 26, y + h - 4), playing ? th.text : th.sub);
}
static const wchar_t *GestureAction(int code)
{
    switch (code) {
    case 0: return L"Nenhuma";
    case 1: return L"Tocar / pausar";
    case 2: return L"Faixa anterior";
    case 3: return L"Próxima faixa";
    case 4: return L"Assistente de voz";
    case 6: return L"Controle de ruído";
    case 11: return L"Aumentar volume";
    case 12: return L"Diminuir volume";
    default: return L"Indisponível";
    }
}

// The bundled SVG has one absolute M/L/C/Z wordmark path on a yellow field.
static void BaseusLogo(float x, float y, float width)
{
    static ID2D1PathGeometry *mark = nullptr;
    if (!mark) {
        HRSRC resource = FindResourceW(g_inst, MAKEINTRESOURCEW(40), RT_RCDATA);
        if (!resource) return;
        const char *data = (const char *)LockResource(LoadResource(g_inst, resource));
        if (!data) return;
        std::string svg(data, SizeofResource(g_inst, resource));
        auto start = svg.find(" d=\"");
        if (start == std::string::npos) return;
        start += 4;
        auto end = svg.find('"', start);
        if (end == std::string::npos) return;
        svg[end] = 0;
        const char *paths[] = {svg.c_str() + start, nullptr};
        mark = SvgGeometry(paths);
        if (!mark) return;
    }
    float k = width / 1200.f;
    Round(D2D1::RectF(x, y, x + width, y + 368*k), 4, Rgb(0xfff100));
    D2D1_MATRIX_3X2_F saved;
    rt->GetTransform(&saved);
    rt->SetTransform(D2D1::Matrix3x2F::Scale(k,k) * D2D1::Matrix3x2F::Translation(x,y) * saved);
    ID2D1SolidColorBrush *brush = nullptr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(Rgb(0x231815), &brush))) {
        rt->FillGeometry(mark, brush);
        brush->Release();
    }
    rt->SetTransform(saved);
}
static constexpr float headerTitleX = 69, headerBatteryX = W - 157, batterySpacing = 57;
static void DeviceHeader(bool baseusProfile, float titleEnd)
{
    // One visual grid for both brands: logo, two lines of text, levels, close.
    if (baseusProfile) BaseusLogo(16, 26, 42);
    else {
        rt->SetTransform(D2D1::Matrix3x2F::Scale(.55f, .55f));
        Logo(25, 44);
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }
    Text(baseusProfile ? L"Bass EP10 Pro" : L"MeloBuds Pro", fTitle,
         D2D1::RectF(headerTitleX, 10, titleEnd, 35), th.text);
    auto close = D2D1::RectF(W - 41, 18, W - 12, 48);
    if (Hover(close)) Round(close, 6, th.cardHover);
    Icon(ico::Close, close, Hover(close) ? th.text : th.sub);
    AddArea(close, hClose);
}

static void ShortcutRow(int i, float y)
{
    const auto &binding = shortcuts::bindings[i];
    auto rect = D2D1::RectF(16, y, W - 16, y + 42);
    bool active = editingShortcut == i;
    Round(rect, 6, Hover(rect) ? th.cardHover : th.card, active ? &th.accent : &th.border);
    Text(i == shortcuts::CycleNoise ? L"Alternar modos" : binding.label, fBody,
         D2D1::RectF(30, y, 164, y + 42), th.text);
    auto label = active ? std::wstring(L"Pressione as teclas") : shortcuts::Label(binding.chord);
    if (!active && binding.chord && !binding.registered) label += L" (em uso)";
    Text(label.c_str(), fSmall, D2D1::RectF(165, y, W - 30, y + 42),
         active ? th.accent : th.sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
    AddArea(rect, (Hit)(hShortcutFirst + i));
}

static void CaseBatteryFooter(int pct)
{
    const auto level = pct < 0 || pct > 100 ? std::wstring(L"—") : std::to_wstring(pct) + L"%";
    const float cx = (W - 24 - TextWidth(level, fSmall)) / 2;
    const float cy = H - 27;
    Round(D2D1::RectF(cx,cy-6,cx+17,cy+6), 4, th.sub);
    Round(D2D1::RectF(cx,cy-2,cx+17,cy-1), 0, th.bg);
    Round(D2D1::RectF(cx+7,cy+1,cx+10,cy+2.5f), .75f, th.bg);
    Text(level, fSmall, D2D1::RectF(cx+24,cy-10,W-48,cy+10), th.sub);
}

static void PanelFooter(bool settings)
{
    // footer: Windows Bluetooth settings (left) and our settings (right), same size
    D2D1_RECT_F btn = D2D1::RectF(14, H - 44, 48, H - 10), set = D2D1::RectF(W - 48, H - 44, W - 14, H - 10);
    if (Hover(btn))
        Round(btn, 6, th.cardHover);
    Icon(ico::Bluetooth, btn, Hover(btn) ? th.text : th.sub, true);
    AddArea(btn, hBt);
    if (settings || Hover(set))
        Round(set, 6, th.cardHover);
    Icon(ico::Settings, set, (settings) ? th.accent : Hover(set) ? th.text : th.sub, true);
    AddArea(set, hSettings);
}

static void Paint(HWND h)
{
    if (!rt)
        return;
    areas.clear();
    sliders.clear();
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));   // the acrylic backdrop shows through

    if (tab == 6) {
        Text(L"Vincular fone", fCard, D2D1::RectF(18, 8, W - 44, 39), th.text);
        Text(L"Selecione o modelo que deseja controlar.", fSmall, D2D1::RectF(18, 36, W - 16, 57), th.sub);
        auto close = D2D1::RectF(W - 44, 14, W - 12, 46);
        Icon(ico::Close, close, th.sub);
        AddArea(close, hClose);
        rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -kTop));
        for (int i = 0; i < 2; ++i) {
            float y = 98.f + 72.f * i;
            bool selected = (i == 1) == usingBaseus.load();
            auto card = D2D1::RectF(16, y, W - 16, y + 62);
            Round(card, 8, Hover(card) ? th.cardHover : th.card, selected ? &th.accent : &th.border);
            if (i == 1) {
                BaseusLogo(30, y + 23, 52);
            } else {
                D2D1_MATRIX_3X2_F saved;
                rt->GetTransform(&saved);
                rt->SetTransform(D2D1::Matrix3x2F::Scale(.66f, .66f) *
                                 D2D1::Matrix3x2F::Translation(29, y + 20) * saved);
                Logo(0, 0);
                rt->SetTransform(saved);
            }
            Text(i ? L"Bass EP10 Pro" : L"MeloBuds Pro", fTitle, D2D1::RectF(98,y,W-60,y+62), th.text);
            if (selected) Icon(ico::Check, D2D1::RectF(W-59,y,W-25,y+62), th.accent);
            AddArea(card, i ? hBaseus : hQcyModel);
        }
        Toggle(317, L"Iniciar com o Windows", StartupOn(), hStartup, true, ico::Startup);
        IconChip(D2D1::RectF(16, 256, W-16, 302), ico::Bluetooth, L"Parear no Windows", false, hBt, true);
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) { rt->Release(); rt = nullptr; }
        return;
    }
    if (tab == 5 || tab == 7 || tab == 8 || tab == 9 || tab == 10) {
        auto s = baseus::Snapshot();
        pulsing = false;
        DeviceHeader(true, headerBatteryX - 9);
        const bool seen = s.mode >= 0;
        Round(D2D1::RectF(headerTitleX, 40, headerTitleX + 6, 46), 3.f,
              s.busy || s.warning ? th.accent : seen ? Rgb(0x3ccb7f) : th.sub);
        Text(s.status, fSmall,
             D2D1::RectF(headerTitleX + 13, 33, headerBatteryX - 8, 54), th.sub);
        BatteryMini(headerBatteryX, 33, 0, s.left, s.leftCharging, true);
        BatteryMini(headerBatteryX + batterySpacing, 33, 1, s.right, s.rightCharging, true);
        rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -kTop));
        Tabs(92);
        const auto &e = s.extras;
        const bool available = !s.busy && seen;
        if (tab == 9) {
            Section(L"Gestos de toque", 139);
            const wchar_t *layoutNames[] = {L"Duplo",L"Triplo",L"Segurar",L"Simples"};
            Text(L"Esquerdo", fCardSub, D2D1::RectF(91,166,209,186), th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
            Text(L"Direito", fCardSub, D2D1::RectF(215,166,343,186), th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
            for (int i = 0; i < 4; ++i) {
                float y = 193.f + 46*i;
                Text(layoutNames[i], fSmall, D2D1::RectF(16,y,85,y+40), th.text);
                for (int side = 0; side < 2; ++side) {
                    float x = 88.f + side*130;
                    Chip(D2D1::RectF(x,y,x+125,y+40), GestureAction(e.gesture[i][side]), false,
                         (Hit)(hEpGesture + 2*i + side), !s.busy && e.gesture[i][side] >= 0);
                }
            }
            Chip(D2D1::RectF(16,395,152,431), L"Voltar aos atalhos", false, hTabKeys, true);
        } else if (tab == 7) {
            Section(L"Áudio espacial", 139);
            const wchar_t *spatial[] = {L"Desligado", L"Música", L"Cinema", L"Jogo"};
            const char *symbols[] = {ico::Power, ico::Music, ico::Spatial, ico::Game};
            float width = (W - 32 - 18) / 4;
            for (int i = 0; i < 4; ++i) {
                float x = 16 + i * (width + 6);
                IconChip(D2D1::RectF(x,165,x+width,217), symbols[i], spatial[i], e.spatial == i,
                         (Hit)(hEpSpatial+i), available && e.spatial >= 0);
            }
            Section(L"Controle de ruído", 235);
            Segmented(261, {L"Normal",L"Cancelamento",L"Transparência"}, s.mode, hBaseusOff, available,
                      {ico::Headphone,ico::Shield,ico::Ear});
            Section(L"Ambiente de cancelamento", 313);
            const wchar_t *names[] = {L"Adaptativo", L"Interior", L"Exterior", L"Transporte"};
            const char *icons[] = {ico::Equalizer, ico::Home, ico::Leaf, ico::Bus};
            const int scenes[] = {104,102,103,101};
            for (int i = 0; i < 4; ++i) {
                float x = 16 + (i % 2) * ((W - 26) / 2);
                float y = 338.f + (i / 2) * 49.f;
                IconChip(D2D1::RectF(x,y,x+(W-38)/2,y+46), icons[i], names[i], s.mode == 1 && s.parameter == scenes[i],
                     (Hit)(hBaseusSceneFirst+i), available);
            }
            Section(L"Intensidade manual", 451);
            Segmented(477, {L"1", L"2", L"3", L"4", L"5"}, s.mode == 1 && s.parameter <= 5 ? s.parameter-1 : -1,
                      (Hit)(hBaseusSceneFirst+4), available,
                      {ico::Level1, ico::Level2, ico::Level3, ico::Level4, ico::Level5});
        } else if (tab == 10) {
            Section(L"Configurações", 139);
            Toggle(165, L"Iniciar com o Windows", StartupOn(), hStartup, true, ico::Startup);
            IconChip(D2D1::RectF(16,215,W-16,260), ico::Refresh, L"Atualizar dados dos fones", false, hBaseusRefresh, !s.busy);
            IconChip(D2D1::RectF(16,268,W-16,313), ico::Swap, L"Trocar fone vinculado", false, hModels, true);
        } else if (tab == 8) {
            Section(L"Atalhos de teclado", 141);
            ShortcutRow(shortcuts::CycleNoise, 171);
            for (int i = 0; i < 3; ++i) ShortcutRow(i, 218.f + 47 * i);
            Text(shortcutMessage ? shortcutMessage : editingShortcut >= 0
                 ? L"Ctrl, Alt ou Shift + tecla · Del limpa · Esc cancela"
                 : L"Clique em uma ação para definir seu atalho.",
                 fSmall, D2D1::RectF(16, 371, W-16, 410), th.sub);
            Section(L"Controles nos fones", 425);
            IconChip(D2D1::RectF(16,452,W-16,504), ico::Ear, L"Configurar gestos de toque", false, hBaseusExtras, true);
        } else {
            Section(L"Fones", 139);
            Toggle(165, L"Modo jogo (baixa latência)", e.game == 1, hEpGame, available && e.game >= 0, ico::Game);
            Toggle(209, L"LDAC no fone", e.ldac == 1, hEpLdac, available && e.ldac >= 0, ico::Music);
            Section(L"Espectro do que está tocando", 269);
            Spectrum(295, 221);

            CaseBatteryFooter(e.caseLevel);
        }
        if (!s.busy && (!seen || s.warning))
            Text(s.note, fSmall, D2D1::RectF(16,525,W-16,556), th.sub);
        PanelFooter(tab == 10);
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) { rt->Release(); rt = nullptr; }
        return;
    }
    Codec cur = CurrentCodec();
    int sw = g_switching;
    std::wstring link = LinkStatus(), note;
    bool busy;
    {
        std::lock_guard<std::mutex> lk(g.m);
        busy = g.busy;
        note = g.busy ? L"aplicando nos fones..." : g.note;
    }

    // header

    const float batX = headerBatteryX;
    const float hiResX = batX - 36;
    const bool hiRes = cur == Codec::Ldac && sw < 0 && LinkRate() >= 88200;
    float headEnd = (hiRes ? hiResX : batX) - 8;          // title and status stop here
    DeviceHeader(false, headEnd);
    // connection state: a coloured dot (pulsing while something is in progress) and a short text
    enum { Ok, Partial, Busy, Searching, Error } st;
    std::wstring status;
    bool audio = AudioConnected();
    if (sw >= 0) {
        st = Busy;
        status = L"Trocando o codec...";
    } else if (busy) {
        st = Busy;
        status = L"Aplicando nos fones...";
    } else if (cur == Codec::Ldac) {
        if (!link.empty())
            st = Ok, status = link;
        else if (!note.empty())
            st = Error, status = note;
        else
            st = Searching, status = L"Conectando o LDAC...";
    } else if (!audio) {
        st = Searching;
        status = g_addr ? L"Procurando os fones..." : L"Pareie os QCY MeloBuds no Windows";
    } else if (!note.empty()) {
        st = Partial;   // audio fine, but their BLE side (settings, battery) is held elsewhere
        status = std::wstring(cur == Codec::Sbc ? L"SBC" : L"AAC") + L" · ajustes em uso no celular";
    } else {
        st = Ok;
        status = std::wstring(L"Conectado · ") + (cur == Codec::Sbc ? L"SBC" : L"AAC");
    }
    D2D1_COLOR_F dot = st == Ok ? Rgb(0x3CCB7F) : st == Partial ? Rgb(0xF2A93B) : st == Busy ? Rgb(0x4CC2FF)
                     : st == Searching ? Rgb(0xF2A93B) : Rgb(0xFF5F5F);
    pulsing = st == Busy || st == Searching;
    Round(D2D1::RectF(headerTitleX, 40, headerTitleX + 6, 46), 3, dot);
    // a longer state (phone holds the settings, LDAC link details) wraps to a second line
    if (TextWidth(status, fSmall) <= headEnd - headerTitleX - 14)
        Text(status, fSmall, D2D1::RectF(headerTitleX + 14, 34, headEnd, 50), th.sub);
    else {
        fSmall->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        ID2D1SolidColorBrush *sb;
        rt->CreateSolidColorBrush(th.sub, &sb);
        fSmall->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fSmall->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        rt->DrawTextW(status.c_str(), (UINT32)status.size(), fSmall, D2D1::RectF(headerTitleX + 14, 34, headEnd, 66), sb,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
        sb->Release();
    }
    if (hiRes) HiResBadge(hiResX, 12, 30);

    // battery
    int l, r;
    bool lc, rc;
    {
        std::lock_guard<std::mutex> lk(g.m);
        l = g.left; r = g.right; lc = g.leftChg; rc = g.rightChg;
    }
    if (demo) { l = r = 100; lc = rc = false; }
    BatteryMini(batX, 33, 0, l, lc);
    BatteryMini(batX + batterySpacing, 33, 1, r, rc);

    rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -kTop));   // below the header
    Tabs(92);

    // page transition: the new page slides in from the side and fades in
    float tr = AnimProgress();
    ID2D1Layer *layer = nullptr;
    if (tr < 1 && SUCCEEDED(rt->CreateLayer(&layer))) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                            D2D1::IdentityMatrix(), 0.15f + 0.85f * tr), layer);
        rt->SetTransform(D2D1::Matrix3x2F::Translation(animDir * (1 - tr) * 28, -kTop));
    }
    bool ble = sw < 0;

    if (tab == 0) {
        // codec cards
        Section(L"Codec", 132);
        struct C { Codec c; const wchar_t *t, *s; Hit h; } cards[] = {
            { Codec::Aac, L"AAC", L"até 48 kHz", hAac }, { Codec::Sbc, L"SBC", L"até 48 kHz", hSbc }, { Codec::Ldac, L"LDAC", L"até 96 kHz", hLdac } };
        float cw = (W - 32 - 16) / 3;
        for (int i = 0; i < 3; i++) {
            D2D1_RECT_F rc2 = D2D1::RectF(16 + i * (cw + 8), 156, 16 + i * (cw + 8) + cw, 222);
            bool sel = cards[i].c == cur && sw < 0;
            bool target = sw == (int)cards[i].c;
            bool hv = Hover(rc2) && sw < 0;
            if (sel)
                Round(rc2, 8, Faint(th.accent, .12f), &th.accent);
            else
                Round(rc2, 8, hv ? th.cardHover : th.card, target ? &th.accent : &th.border);
            D2D1_COLOR_F tc = sel && th.dark ? th.accent : th.text, sc = th.sub;
            CodecBadge(cards[i].c == Codec::Aac ? 0 : cards[i].c == Codec::Sbc ? 1 : 2, (rc2.left + rc2.right) / 2, rc2.top + 25, tc);

            std::wstring sub = cards[i].s;
            if (sel) {   // the codec in use: the rate it actually runs at
                if (cur == Codec::Ldac) {
                    unsigned hz = LinkRate();
                    if (hz)
                        sub = RateText(hz);
                } else if (unsigned hz = WindowsRate()) {
                    sub = RateText(hz);
                }
            }
            if (target) {
                static const wchar_t *dots[] = { L"trocando", L"trocando.", L"trocando..", L"trocando..." };
                sub = dots[anim % 4];
            }
            Text(sub, fCardSub, D2D1::RectF(rc2.left, rc2.top + 39, rc2.right, rc2.top + 59), sc, DWRITE_TEXT_ALIGNMENT_CENTER);
            AddArea(rc2, cards[i].h, sw < 0);
        }

        // LDAC quality: only while LDAC is the codec
        float y = 232;
        if (cur == Codec::Ldac && sw < 0) {
            Section(L"Qualidade LDAC", y);
            std::string q = QualitySetting();
            int qs = q == "HQ" ? 1 : q == "SQ" ? 2 : q == "MQ" ? 3 : 0;
            Segmented(y + 24, { L"Automática", L"990", L"660", L"330" }, qs, hQ0, true);
            y += 68;
        }

        Section(L"Fones", y);
        Toggle(y + 24, L"Modo jogo (baixa latência)", Value(kLowLatency) == 1, hGame, ble, ico::Game);
        Toggle(y + 68, L"Detecção de uso (pausa ao tirar)", Value(kWear) == 1, hWear, ble, ico::Ear);

        float sy = y + 112 + 34;                     // under the toggles, to the footer
        Section(L"Espectro do que está tocando", sy - 24);
        Spectrum(sy, H - 56 - sy, &cur);



    } else if (tab == 1) {
        // sound effects: 7 presets + custom
        Section(L"Efeitos sonoros", 132);
        int eq = Value(kEq);
        bool isCustom = eq == 255 || eq == 128 || eq == 122;
        float tw = (W - 32 - 18) / 4;
        for (int i = 0; i < 8; i++) {
            static const char *tileIcon[] = { ico::Spatial, ico::Music, ico::Mic, ico::Speakers, ico::Bolt, ico::Leaf, ico::Piano, ico::Equalizer };
            float x = 16 + (i % 4) * (tw + 6), y = 156 + (i / 4) * 54.0f;
            D2D1_RECT_F tr = D2D1::RectF(x, y, x + tw, y + 48);
            bool sel = i < 7 ? eq == kPresets[i].id : isCustom;
            bool en = ble && !(i < 7 && kPresets[i].id == 10 && cur == Codec::Ldac);
            if (sel)
                Round(tr, 8, en ? Faint(th.accent, .12f) : th.card, en ? &th.accent : &th.border);
            else
                Round(tr, 8, en && Hover(tr) ? th.cardHover : th.card, &th.border);
            D2D1_COLOR_F c = sel && en && th.dark ? th.accent : en ? th.text : th.sub;
            Icon(tileIcon[i], D2D1::RectF(x, y + 4, x + tw, y + 26), c, true);
            Text(i < 7 ? kPresets[i].name : L"Personalizado", fCardSub, D2D1::RectF(x + 2, y + 26, x + tw - 2, y + 44), c,
                 DWRITE_TEXT_ALIGNMENT_CENTER);
            AddArea(tr, i < 7 ? (Hit)(hEq0 + i) : hEqCustom, en);
        }

        // noise control
        Section(L"Controle de ruído", 270);
        int mode = Value(kAnc), scene = Value(kAnc, 1), level = Value(kAnc, 2);
        Segmented(294, { L"Cancelamento", L"Transparente", L"Normal" }, mode == 1 ? 0 : mode == 3 ? 1 : mode == 2 ? 2 : -1, hAncOn, ble,
                  { ico::Shield, ico::Ear, ico::Headphone });
        if (mode == 1) {
            const wchar_t *names[] = { L"Adaptativo", L"Interior", L"Viagens", L"Barulho", L"Vento" };
            const char *icons[] = { ico::Sparkle, ico::Home, ico::Plane, ico::Loud, ico::Wind };
            const int ids[] = { 5, 1, 2, 3, 4 };
            float cw2 = (W - 32 - 16) / 5;
            for (int i = 0; i < 5; i++) {
                D2D1_RECT_F cr = D2D1::RectF(16 + i * (cw2 + 4), 336, 16 + i * (cw2 + 4) + cw2, 378);
                IconChip(cr, icons[i], names[i], scene == ids[i] || (i == 0 && scene == 0), (Hit)(hScene0 + i), ble);
            }
            if (scene == 5 || scene == 0) {
                Text(L"Intensidade automática conforme o ambiente", fSmall, D2D1::RectF(16, 384, W - 16, 408), th.sub);
            } else {
                bool adjustable = scene >= 1 && scene <= 3;
                Text(L"Intensidade", fSmall, D2D1::RectF(16, 384, 110, 408), adjustable ? th.text : th.sub);
                DrawSlider(D2D1::RectF(112, 388, W - 70, 404), 0, 2, level < 0 ? 0 : level, hSlIntensity, false, ble && adjustable);
                static const wchar_t *lv[] = { L"Leve", L"Média", L"Forte" };
                int shown = dragging == hSlIntensity ? dragVal : level;
                Text(adjustable ? lv[shown < 0 ? 0 : shown > 2 ? 2 : shown] : L"—", fSmall, D2D1::RectF(W - 62, 384, W - 16, 408), th.sub,
                     DWRITE_TEXT_ALIGNMENT_TRAILING);
            }
        } else if (mode == 3) {
            bool vocal = scene == 2;
            Text(L"Nível", fSmall, D2D1::RectF(16, 338, 110, 362), vocal ? th.sub : th.text);
            int lvl = scene == 1 && level >= 1 ? level : 4;
            DrawSlider(D2D1::RectF(112, 342, W - 70, 358), 1, 6, lvl, hSlTrans, false, ble && !vocal);
            int shown = dragging == hSlTrans ? dragVal : lvl;
            Text(vocal ? L"—" : std::to_wstring(shown) + L" de 6", fSmall, D2D1::RectF(W - 62, 338, W - 16, 362), th.sub,
                 DWRITE_TEXT_ALIGNMENT_TRAILING);
            Chip(D2D1::RectF(16, 370, 200, 396), L"Aprimoramento vocal", vocal, hVocal, ble);
        } else {
            Text(L"Sem cancelamento nem transparência", fSmall, D2D1::RectF(16, 336, W - 16, 360), th.sub);
        }

        // balance
        int bal = Value(kBalance);
        if (bal < 0)
            bal = 50;
        int shownBal = dragging == hSlBalance ? dragVal : bal;
        Section(L"Equilíbrio", 420);
        D2D1_RECT_F reset = D2D1::RectF(W - 100, 420, W - 16, 440);
        Text(L"Centralizar", fSmall, reset, Hover(reset) ? th.accent : th.sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
        AddArea(reset, hBalReset, ble);
        int lp = shownBal <= 50 ? 100 : (100 - shownBal) * 2, rp = shownBal >= 50 ? 100 : shownBal * 2;
        Text(L"E " + std::to_wstring(lp) + L"%", fSmall, D2D1::RectF(16, 444, 70, 468), th.sub);
        Text(std::to_wstring(rp) + L"% D", fSmall, D2D1::RectF(W - 70, 444, W - 16, 468), th.sub, DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawSlider(D2D1::RectF(76, 448, W - 76, 464), 0, 100, bal, hSlBalance, false, ble);
    } else if (tab == 2) {
        // custom EQ editor: 10 bands, -8..+8 dB
        if (!customLoaded) {
            LoadCustom(custom);
            customLoaded = true;
        }
        Section(L"Equalizador personalizado", 132);
        Text(L"+8 dB", fCardSub, D2D1::RectF(16, 158, 60, 172), th.sub);
        Text(L"0", fCardSub, D2D1::RectF(16, 237, 60, 251), th.sub);
        Text(L"−8 dB", fCardSub, D2D1::RectF(16, 316, 60, 330), th.sub);
        float x0 = 62, step = (W - 16 - x0) / 10;
        for (int i = 0; i < 10; i++) {
            float cx = x0 + step * i + step / 2;
            DrawSlider(D2D1::RectF(cx - 3, 164, cx + 3, 324), -8, 8, custom[i], (Hit)(hSlCustom0 + i), true, true);
            Text(kCustomLabel[i], fCardSub, D2D1::RectF(cx - step / 2, 334, cx + step / 2, 350), th.sub, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
        D2D1_RECT_F apply = D2D1::RectF(W - 16 - 120, 372, W - 16, 404), back = D2D1::RectF(16, 372, 136, 404),
                    zero = D2D1::RectF(146, 372, W - 146, 404);
        Chip(back, L"Voltar", false, hCustBack, true);
        Chip(zero, L"Zerar", false, hCustZero, true);
        Chip(apply, L"Aplicar", true, hCustApply, ble);
        Text(L"Cada faixa vai de −8 a +8 dB, como no app da QCY.", fSmall, D2D1::RectF(16, 414, W - 16, 434), th.sub);
    } else if (tab == 4) {
        Section(L"Controle de ruído", 132);
        Section(L"Codec", 360);
        const int order[] = { shortcuts::CycleNoise, 0, 1, 2, 3, 4, 5 };
        for (int row = 0; row < _countof(order); ++row) {
            int i = order[row];
            ShortcutRow(i, row < 4 ? 160.f + row * 47 : 388.f + (row - 4) * 47);
        }
        Text(shortcutMessage ? shortcutMessage : editingShortcut >= 0
             ? L"Ctrl, Alt ou Shift + tecla · Del limpa · Esc cancela"
             : L"Clique em uma ação para definir seu atalho.", fSmall,
             D2D1::RectF(16, 527, W - 16, 560), th.sub);
    } else {
        // settings page (gear, or "Configurações" in the tray menu)
        Section(L"Configurações", 132);
        Toggle(160, L"Iniciar com o Windows", StartupOn(), hStartup, true, ico::Startup);
        D2D1_RECT_F rr = D2D1::RectF(16, 206, W - 16, 246);
        Round(rr, 6, Hover(rr) && ble ? th.cardHover : th.card, &th.border);
        Icon(ico::Refresh, D2D1::RectF(26, 206, 50, 246), ble ? th.text : th.sub);
        Text(L"Atualizar dados dos fones", fBody, D2D1::RectF(58, 206, W - 30, 246), ble ? th.text : th.sub);
        AddArea(rr, hRefresh, ble);
        D2D1_RECT_F br = D2D1::RectF(16, 252, W - 16, 292);
        Round(br, 6, Hover(br) ? th.cardHover : th.card, &th.border);
        Icon(ico::Bluetooth, D2D1::RectF(26, 252, 50, 292), th.text);
        Text(L"Configurações de Bluetooth do Windows", fBody, D2D1::RectF(58, 252, W - 30, 292), th.text);
        AddArea(br, hBt);
        D2D1_RECT_F back = D2D1::RectF(16, 306, 136, 338);
        Round(back, 6, Hover(back) ? th.cardHover : th.card, &th.border);
        Icon(ico::Back, D2D1::RectF(24, 306, 44, 338), th.text);
        Text(L"Voltar", fBody, D2D1::RectF(48, 306, 136, 338), th.text);
        AddArea(back, hTabGeral);
        auto ep10 = D2D1::RectF(144, 306, W - 16, 338);
        Round(ep10, 6, Hover(ep10) ? th.cardHover : th.card, &th.border);
        Icon(ico::Headphone, D2D1::RectF(151, 306, 177, 338), th.text);
        Text(L"Vincular fone", fBody, D2D1::RectF(182, 306, W - 20, 338), th.text);
        AddArea(ep10, hModels);
        Text(L"BudPanel " QCYD_VERSION_WSTR L" · github.com/pfeihmartins/budpanel", fSmall, D2D1::RectF(16, 350, W - 16, 370), th.sub);

    }
    (void)busy;
    if (layer) {
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        rt->PopLayer();
        layer->Release();
    }
    rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -kTop));

    PanelFooter(tab == 3);

    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        rt->Release();
        rt = nullptr;
    }
}

static void ApplyCustom()
{
    std::vector<Band> bands;
    for (int i = 0; i < 10; i++)
        bands.push_back({ kCustomHz[i], (float)custom[i], 1.0f, 0 });
    SaveCustom(custom);
    RunBle({ EqFrame(kCustomEq, bands) });
}

static void Click(Hit hh)
{
    int anc1 = Value(kAnc, 1), anc2 = Value(kAnc, 2);
    if (hh >= hShortcutFirst && hh <= hShortcutLast) {
        editingShortcut = hh - hShortcutFirst;
        shortcutMessage = nullptr;
        SetFocus(g_panel);
        return;
    }
    if (hh >= hEpGame && hh <= hEpGestureLast) {
        auto snapshot = baseus::Snapshot();
        if (snapshot.busy) return;
        baseus::Edit edit;
        if (hh >= hEpGesture) {
            edit.feature = baseus::Feature::Gesture;
            edit.layout = (hh - hEpGesture) / 2;
            edit.side = (hh - hEpGesture) % 2;
            HMENU menu = CreatePopupMenu();
            if (!menu) return;
            for (int code : {0,1,2,3,4,6,11,12}) {
                if (edit.layout == 3 && code > 1) continue;
                AppendMenuW(menu, MF_STRING | (snapshot.extras.Read(edit) == code ? MF_CHECKED : 0),
                            code + 1, GestureAction(code));
            }
            POINT pt;
            GetCursorPos(&pt);
            modal = true;
            int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, g_panel, nullptr);
            modal = false;
            DestroyMenu(menu);
            if (!choice) return;
            edit.value = choice - 1;
        } else if (hh >= hEpSpatial) {
            edit.feature = baseus::Feature::Spatial;
            edit.value = hh - hEpSpatial;
        } else {
            edit.feature = hh == hEpGame ? baseus::Feature::Game : baseus::Feature::Ldac;
            edit.value = snapshot.extras.Read(edit) == 0;
        }
        if (snapshot.extras.Read(edit) >= 0 && snapshot.extras.Read(edit) != edit.value)
            baseus::Request(-1, false, -1, edit);
        return;
    }
    if (hh >= hBaseusSceneFirst && hh <= hBaseusSceneLast) {
        static constexpr int parameters[] = {104, 102, 103, 101, 1, 2, 3, 4, 5};
        baseus::Request(1, false, parameters[hh - hBaseusSceneFirst]);
        return;
    }
    switch (hh) {
    case hBaseusExtras: SetTab(9); break;
    case hBaseusScenes: SetTab(7); break;
    case hBaseusHome: SetTab(5); break;
    case hTabGeral: SetTab(usingBaseus ? 5 : 0); break;
    case hTabSom: SetTab(usingBaseus ? 7 : 1); break;
    case hAac: SwitchCodec(Codec::Aac); break;
    case hSbc: SwitchCodec(Codec::Sbc); break;
    case hLdac: SwitchCodec(Codec::Ldac); break;
    case hQ0: WriteQualitySetting("Auto"); break;
    case hQ1: WriteQualitySetting("HQ"); break;
    case hQ2: WriteQualitySetting("SQ"); break;
    case hQ3: WriteQualitySetting("MQ"); break;
    case hGame: RunBle({ Frame({ kLowLatency, 1, (uint8_t)(Value(kLowLatency) == 1 ? 2 : 1) }) }); break;
    case hWear: {
        int music = Value(kWear, 1), ai = Value(kWear, 2);
        RunBle({ Frame({ kWear, 3, (uint8_t)(Value(kWear) == 1 ? 0 : 1), (uint8_t)(music < 0 ? 1 : music), (uint8_t)(ai < 0 ? 1 : ai) }) });
        break;
    }
    case hBt: ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL); break;
    // sound
    case hEq0: case hEq1: case hEq2: case hEq3: case hEq4: case hEq5: case hEq6: {
        const Preset &p = kPresets[hh - hEq0];
        std::vector<std::vector<uint8_t>> frames;
        if (p.id == 10 && Value(kLdac) == 1)   // spatial audio needs the earbuds' LDAC off (they reboot)
            frames.push_back(Frame({ kLdac, 1, 2 }));
        frames.push_back(EqFrame(p.id, std::vector<Band>(p.b, p.b + 6)));
        RunBle(frames);
        break;
    }
    case hEqCustom: SetTab(2); break;
    case hTabKeys: SetTab(usingBaseus ? 8 : 4); break;
    case hSettings: SetTab(usingBaseus ? (tab == 10 ? 5 : 10) : (tab == 3 ? 0 : 3)); break;
    case hModels: SetTab(6); break;
    case hBaseus: case hQcyModel: {
        DWORD model = hh == hBaseus ? 1 : 0;
        if (model && !usingBaseus && (g_switching >= 0 || RadioOnWinUsb())) {
            MessageBoxW(g_panel, L"Volte ao codec AAC ou SBC antes de usar o Bluetooth do Windows com o Baseus.", L"Vincular fone", MB_OK);
            break;
        }
        if (RegSetKeyValueW(HKEY_CURRENT_USER, profileKey, L"ActiveModel", REG_DWORD, &model, sizeof(model)) != ERROR_SUCCESS) break;
        chooseOnOpen = false;
        usingBaseus = model != 0;
        LoadTheme();
        SetWindowTextW(g_panel, ActiveModel());
        SetTab(model ? 5 : 0);
        if (model) baseus::Request(-1); else RunBle({});
        UpdateTip();
        break;
    }
    case hBaseusRefresh: baseus::Request(-1); break;
    case hBaseusOff: case hBaseusOn: case hBaseusTrans: baseus::Request(hh - hBaseusOff); break;
    case hStartup: ToggleStartup(); break;
    case hClose: PostMessageW(g_panel, WM_CLOSE, 0, 0); break;
    case hRefresh: RunBle({}); break;
    case hAncOn: {   // last noise-cancelling scene, or adaptive
        uint8_t sc = Value(kAnc) == 1 && anc1 >= 1 ? (uint8_t)anc1 : 5;
        RunBle({ Frame({ kAnc, 3, 1, sc, (uint8_t)(sc >= 1 && sc <= 3 && anc2 >= 0 ? anc2 : 0) }) });
        break;
    }
    case hAncTrans: RunBle({ Frame({ kAnc, 3, 3, 1, 4 }) }); break;
    case hAncOff: RunBle({ Frame({ kAnc, 3, 2, 0, 0 }) }); break;
    case hScene0: case hScene1: case hScene2: case hScene3: case hScene4: {
        static const uint8_t ids[] = { 5, 1, 2, 3, 4 };
        uint8_t sc = ids[hh - hScene0];
        uint8_t lvl = sc >= 1 && sc <= 3 ? (uint8_t)(anc2 >= 0 && anc2 <= 2 ? anc2 : 1) : 0;
        RunBle({ Frame({ kAnc, 3, 1, sc, lvl }) });
        break;
    }
    case hVocal: RunBle({ Value(kAnc, 1) == 2 ? Frame({ kAnc, 3, 3, 1, 4 }) : Frame({ kAnc, 3, 3, 2, 0 }) }); break;
    case hBalReset: RunBle({ Frame({ kBalance, 1, 50 }) }); break;
    case hCustBack: SetTab(1); break;
    case hCustZero: for (int &v : custom) v = 0; break;
    case hCustApply: ApplyCustom(); break;
    default: break;
    }
}

// a slider was released at `v`
static void CommitSlider(Hit hh, int v)
{
    if (hh == hSlIntensity) {
        int sc = Value(kAnc, 1);
        if (Value(kAnc) == 1 && sc >= 1 && sc <= 3)
            RunBle({ Frame({ kAnc, 3, 1, (uint8_t)sc, (uint8_t)v }) });
    } else if (hh == hSlTrans) {
        RunBle({ Frame({ kAnc, 3, 3, 1, (uint8_t)v }) });
    } else if (hh == hSlBalance) {
        RunBle({ Frame({ kBalance, 1, (uint8_t)v }) });
    } else if (hh >= hSlCustom0 && hh <= hSlCustom9) {
        custom[hh - hSlCustom0] = v;   // sent with "Aplicar"
    }
}

static void Init()
{
    if (f2d)
        return;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&fdw);
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fwic));
    LoadUiFonts();
    fTitle = Font(15, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fBody = Font(13, DWRITE_FONT_WEIGHT_NORMAL);
    fSmall = Font(12, DWRITE_FONT_WEIGHT_NORMAL);
    fSection = Font(13, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fCard = Font(17, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    fCardSub = Font(11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    fLogo = Font(22, DWRITE_FONT_WEIGHT_BLACK, L"Bahnschrift");
    fBadge = Font(12.5f, DWRITE_FONT_WEIGHT_BOLD, L"Arial");
    fBadgeTight = Font(13.0f, DWRITE_FONT_WEIGHT_BOLD, L"Arial");
    fBadgeLight = Font(8.5f, DWRITE_FONT_WEIGHT_NORMAL, L"Arial");
    fPill = Font(10, DWRITE_FONT_WEIGHT_BOLD);
}

static void CreateTarget(HWND h)
{
    if (rt)
        return;
    RECT c;
    GetClientRect(h, &c);
    float dpi = (float)GetDpiForWindow(h);
    scale = dpi / 96.0f;
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    f2d->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(c.right, c.bottom)), &rt);
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (logo) {
        logo->Release();
        logo = nullptr;
    }
    // QCY icon -> D2D bitmap
    HICON ic = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, (int)(32 * scale), (int)(32 * scale), 0);
    IWICBitmap *wb = nullptr;
    IWICFormatConverter *cv = nullptr;
    if (ic && fwic && SUCCEEDED(fwic->CreateBitmapFromHICON(ic, &wb)) && SUCCEEDED(fwic->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(wb, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        rt->CreateBitmapFromWicBitmap(cv, nullptr, &logo);
    if (cv) cv->Release();
    if (wb) wb->Release();
    if (ic) DestroyIcon(ic);
}

}  // namespace panel

static void PanelRefresh()
{
    if (g_panel)
        InvalidateRect(g_panel, nullptr, FALSE);
}

// ---- Windows 11 flyout motion, as the quick settings / volume flyouts do it: the window
// rises from behind the taskbar, clipped at the taskbar's edge, decelerating into place
// (~300 ms); closing slides it back down behind the edge, accelerating (~180 ms). No fade.
// milliseconds, precise (GetTickCount moves in ~16 ms steps: visible as judder)
static double FlyNow()
{
    LARGE_INTEGER c, fq;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&fq);
    return c.QuadPart * 1000.0 / fq.QuadPart;
}

struct Fly {
    int x = 0, y = 0;                 // final position
    int edge = 0;                     // screen y it emerges from (work-area bottom)
    int w = 0, h = 0, radius = 0;
    double t0 = 0;
    int state = 0;                    // 0 still, 1 opening, 2 closing
};
static Fly s_menuFly;
static const UINT kFlyTimer = 7;

// One frame: move and clip at the taskbar edge (rounded top, straight cut). Nothing is
// repainted: the window was drawn whole before it started (FlyOpen) and DWM keeps those
// pixels, so the part being uncovered is already there. Repainting each frame was the
// flicker: the region grew in one composition and the new pixels arrived in the next,
// showing a black strip at the bottom.
static void FlyFrame(HWND hw, Fly &f, float shown)
{
    int travel = f.edge - f.y;                                // from fully hidden to in place
    int y = f.y + (int)((1 - shown) * travel + 0.5f);
    int visible = f.edge - y;
    HRGN rgn = nullptr;
    if (visible < f.h) {
        rgn = CreateRoundRectRgn(0, 0, f.w + 1, f.h + 1, 2 * f.radius, 2 * f.radius);
        HRGN cut = CreateRectRgn(0, 0, f.w + 1, visible > 0 ? visible : 0);
        CombineRgn(rgn, rgn, cut, RGN_AND);
        DeleteObject(cut);
    }
    SetWindowRgn(hw, rgn, FALSE);                             // the window owns the region now
    SetWindowPos(hw, nullptr, f.x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    if (!rgn)
        InvalidateRect(hw, nullptr, FALSE);                   // in place: back to normal painting
}

// The whole motion in one go, one frame per screen refresh (DwmFlush waits for the next
// composition), instead of a timer that ticks every ~16 ms at best and drifts off the
// refresh: smooth at 60, 120 or 144 Hz. ~300 ms opening, ~180 ms closing, so the brief wait
// here goes unnoticed.
static void FlyApply(HWND hw, Fly &f)
{
    if (!f.state)
        return;
    KillTimer(hw, kFlyTimer);
    int closing = f.state == 2;
    if (!closing)
        f.t0 = FlyNow();   // from the first frame on screen, whatever the setup cost
    float dur = closing ? 180.0f : 300.0f;
    for (;;) {
        float t = (float)((FlyNow() - f.t0) / dur);
        if (t > 1)
            t = 1;
        float shown = closing ? 1 - t * t * t                 // accelerate away (cubic in)
                              : 1 - powf(1 - t, 5);           // decelerate (quint out)
        FlyFrame(hw, f, shown);
        if (t >= 1)
            break;
        DwmFlush();
    }
    f.state = 0;
    if (closing)
        DestroyWindow(hw);
}

static void FlyOpen(HWND hw, Fly &f, int x, int y, int edge, float scale)
{
    RECT r;
    GetWindowRect(hw, &r);
    f = Fly{ x, y, edge, r.right - r.left, r.bottom - r.top, (int)(8 * scale), 0, 1 };
    SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    // draw the whole window once, in place and unclipped but cloaked (invisible): the
    // motion then only moves and clips pixels that already exist
    BOOL cloak = TRUE;
    DwmSetWindowAttribute(hw, 13 /* DWMWA_CLOAK */, &cloak, sizeof(cloak));
    SetWindowPos(hw, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    RedrawWindow(hw, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
    DwmFlush();
    HRGN none = CreateRectRgn(0, 0, 0, 0);
    SetWindowRgn(hw, none, FALSE);                            // hidden below the edge
    SetWindowPos(hw, nullptr, x, edge, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    cloak = FALSE;
    DwmSetWindowAttribute(hw, 13, &cloak, sizeof(cloak));
    SetTimer(hw, kFlyTimer, 1, nullptr);                      // the motion runs from the message loop
}

// The first paint (fonts, logos, the Direct2D target) can take longer than the animation:
// the motion starts once the window has something to show.
static void FlyPainted(Fly &f)
{
    if (f.state == 1 && !f.t0)
        f.t0 = FlyNow();
}

static void FlyClose(HWND hw, Fly &f)
{
    if (!hw || f.state == 2)
        return;
    f.state = 2;
    f.t0 = FlyNow();
    SetTimer(hw, kFlyTimer, 8, nullptr);
}
namespace panelMotion {
static POINT position{};
static int travel, width, height, originX;
static double previous;
static float progress;
static bool opening;

static void Frame(HWND h)
{
    double now = FlyNow();
    progress = std::clamp(progress + (float)(now - previous) / (opening ? 320.f : -230.f), 0.f, 1.f);
    previous = now;
    float remaining = 1.f - progress;
    int offset = (int)(travel * remaining * remaining + 0.5f);
    SetWindowPos(h, nullptr, position.x, position.y + offset, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    SetPanelTrayIcon(progress);
    if (progress > 0.f && progress < 1.f) {
        float reveal = 1.f - remaining * remaining * remaining;
        int left = (int)((originX - travel) * (1.f - reveal));
        int right = width - (int)((width - originX - travel) * (1.f - reveal));
        int top = (int)((height - 2 * travel) * (1.f - reveal));
        HRGN clip = CreateRoundRectRgn(left, top, right + 1, height + 1, 2 * travel, 2 * travel);
        if (clip && !SetWindowRgn(h, clip, TRUE)) DeleteObject(clip);
    } else {
        SetWindowRgn(h, nullptr, TRUE);
    }
    float alpha = progress * progress * (3.f - 2.f * progress);
    SetLayeredWindowAttributes(h, 0, (BYTE)(255.f * alpha + 0.5f), LWA_ALPHA);
    if (progress == (opening ? 1.f : 0.f)) {
        KillTimer(h, kFlyTimer);
        if (!opening) DestroyWindow(h);
    }
}
static void Start(HWND h, bool show)
{
    if (!h || (!show && !opening)) return;
    opening = show;
    previous = FlyNow();
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    if (!animate || !SetTimer(h, kFlyTimer, 15, nullptr))
        progress = show ? 1.f : 0.f;
    Frame(h);
}
}
static void PanelClose()
{
    panel::demo = false;   // the full batteries of --show demo last one opening only
    panelMotion::Start(g_panel, false);
}

static LRESULT CALLBACK PanelProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    using namespace panel;
    switch (msg) {
    case WM_CREATE:
        SetTimer(h, 1, 250, nullptr);
        SetTimer(h, 3, 40, nullptr);   // status dot pulse
        return 0;
    case WM_TIMER:
        if (wp == kFlyTimer) {
            panelMotion::Frame(h);
            return 0;
        }
        if (wp == 3) {
            if (pulsing || ((tab == 0 || tab == 5) && GetTickCount() - analyzer::lastAudio < 2500))
                InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if (wp == 2) {   // page transition frames
            if (AnimProgress() >= 1) {
                KillTimer(h, 2);
                animT0 = 0;
                indFrom = indTo;
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        anim++;
        if (anim % 4 == 0 || g_switching >= 0)
            InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        CreateTarget(h);
        Paint(h);
        EndPaint(h, &ps);

        return 0;
    }
    case WM_LBUTTONDOWN: {
        mouse = { (short)LOWORD(lp), (short)HIWORD(lp) };
        for (auto &s : sliders)
            if (s.enabled && mouse.x / scale >= s.r.left - 10 && mouse.x / scale <= s.r.right + 10 &&
                mouse.y / scale + kTop >= s.r.top - 10 && mouse.y / scale + kTop <= s.r.bottom + 10) {
                dragging = s.h;
                dragVal = SliderValueAt(s, mouse.x / scale, mouse.y / scale + kTop);
                SetCapture(h);
                InvalidateRect(h, nullptr, FALSE);
                break;
            }
        return 0;
    }
    case WM_MOUSEMOVE: {
        mouse = { (short)LOWORD(lp), (short)HIWORD(lp) };
        if (dragging != hNone) {
            for (auto &s : sliders)
                if (s.h == dragging)
                    dragVal = SliderValueAt(s, mouse.x / scale, mouse.y / scale + kTop);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        bool hand = false;
        for (auto &a : areas)
            if (a.enabled && Hover(a.r))
                hand = true;
        SetCursor(LoadCursor(nullptr, hand ? IDC_HAND : IDC_ARROW));
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        mouse = { -1, -1 };
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        return TRUE;
    case WM_ERASEBKGND:
        return 1;   // Direct2D paints everything: no GDI erase in between
    case WM_LBUTTONUP: {
        mouse = { (short)LOWORD(lp), (short)HIWORD(lp) };
        if (dragging != hNone) {
            Hit d = dragging;
            dragging = hNone;
            ReleaseCapture();
            CommitSlider(d, dragVal);
            if (d >= hSlCustom0 && d <= hSlCustom9)
                custom[d - hSlCustom0] = dragVal;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        for (auto &a : areas)
            if (a.enabled && Hover(a.r)) {
                Click(a.h);
                break;
            }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN:
        if (editingShortcut >= 0) {
            if (lp & (1L << 30)) return 0;
            UINT mods = ((GetKeyState(VK_CONTROL) < 0) ? HOTKEYF_CONTROL : 0) |
                        ((GetKeyState(VK_MENU) < 0) ? HOTKEYF_ALT : 0) |
                        ((GetKeyState(VK_SHIFT) < 0) ? HOTKEYF_SHIFT : 0);
            if (wp == VK_ESCAPE) {
                editingShortcut = -1;
                shortcutMessage = nullptr;
            } else if (wp == VK_DELETE && !mods) {
                FinishShortcut(0);
            } else if (wp != VK_CONTROL && wp != VK_MENU && wp != VK_SHIFT) {
                if (mods && GetKeyState(VK_LWIN) >= 0 && GetKeyState(VK_RWIN) >= 0)
                    FinishShortcut(MAKEWORD(wp, mods | ((lp & (1L << 24)) ? HOTKEYF_EXT : 0)));
                else shortcutMessage = L"Use Ctrl, Alt ou Shift junto com uma tecla.";
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if (msg == WM_SYSKEYDOWN) break;
        if (wp == VK_ESCAPE)
            PanelClose();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE && !modal && GetTickCount() > panel::pinUntil)
            PanelClose();
        return 0;
    case WM_CLOSE:
        PanelClose();
        return 0;
    case WM_DPICHANGED:
        if (rt) {
            rt->Release();
            rt = nullptr;
        }
        return 0;
    case WM_DESTROY:
        KillTimer(h, 1);
        analyzer::Stop();
        if (rt) {
            rt->Release();
            rt = nullptr;
        }
        editingShortcut = -1;
        shortcutMessage = nullptr;
        g_panel = nullptr;
        SetPanelTrayIcon(0.f);
        closedAt = GetTickCount();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Frosted, blurred background as the quick settings flyout. DWMWA_SYSTEMBACKDROP_TYPE does
// not apply to a frameless popup, so this is the composition accent the taskbar tools use
// (user32 SetWindowCompositionAttribute, ACCENT_ENABLE_ACRYLICBLURBEHIND), with the flyout's
// tint. Transparent pixels of the panel show it.
static void Acrylic(HWND hw, bool dark)
{
    struct AccentPolicy { int state, flags; DWORD gradient; int animation; };
    struct CompositionData { int attrib; void *data; SIZE_T size; };
    using SetWcaFn = BOOL(WINAPI *)(HWND, CompositionData *);
    static auto set = (SetWcaFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    if (!set)
        return;
    // tint ABGR: the flyout's grey at ~75%, so text stays readable over any wallpaper
    AccentPolicy a = { 4 /* ACCENT_ENABLE_ACRYLICBLURBEHIND */, 0, dark ? 0xC0202020u : 0xC0F3F3F3u, 0 };
    CompositionData d = { 19 /* WCA_ACCENT_POLICY */, &a, sizeof(a) };
    set(hw, &d);
}

static void StyleFlyout(HWND h)
{
    using namespace panel;
    DWORD corner = 2;   // DWMWCP_ROUND
    DwmSetWindowAttribute(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    BOOL dark = th.dark;
    DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    COLORREF border = th.dark ? RGB(0x3B, 0x3B, 0x3B) : RGB(0xE0, 0xE0, 0xE0);
    DwmSetWindowAttribute(h, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof(border));
    MARGINS glass = { -1, -1, -1, -1 };   // the panel's transparent pixels let DWM's backdrop through
    DwmExtendFrameIntoClientArea(h, &glass);
    Acrylic(h, th.dark);
}

static void ShowPanel()
{
    using namespace panel;
    if (g_panel) {
        PanelClose();
        return;
    }
    // a click on the tray icon while the panel is open first deactivates (closes) it:
    // that click must not open it again
    if (GetTickCount() - closedAt < 400)
        return;
    if (chooseOnOpen) tab = 6;
    else if (usingBaseus) tab = 5;
    else if (tab == 3 || tab == 5 || tab == 6)   // the settings page opens only on request
        tab = 0;
    Init();
    LoadTheme();
    analyzer::Start();
    // size in pixels for the monitor where the taskbar/cursor is
    POINT cur;
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI *)(HMONITOR, int, UINT *, UINT *);
    if (auto fn = (GetDpiForMonitorFn)GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor"))
        fn(mon, 0, &dx, &dy);
    float s = dx / 96.0f;
    int w = (int)(W * s), hh = (int)((H - kTop) * s), m = (int)(12 * s);
    RECT wa = mi.rcWork;
    g_panel = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"QcyTrayPanel", ActiveModel(), WS_POPUP,
                              wa.right - w - m, wa.bottom - hh - m, w, hh, nullptr, nullptr, g_inst, nullptr);
    StyleFlyout(g_panel);
    if (!g_panel) return;
    panelMotion::position = {wa.right - w - m, wa.bottom - hh - m};
    panelMotion::travel = (int)(6 * s);
    panelMotion::width = w;
    panelMotion::height = hh;
    NOTIFYICONIDENTIFIER id{sizeof(id)};
    id.hWnd = g_hwnd;
    id.uID = g_nid.uID;
    RECT icon{};
    int anchor = SUCCEEDED(Shell_NotifyIconGetRect(&id, &icon)) ?
                 (icon.left + icon.right) / 2 - panelMotion::position.x : w / 2;
    panelMotion::originX = std::clamp(anchor, m, w - m);
    panelMotion::progress = 0.f;
    SetLayeredWindowAttributes(g_panel, 0, 0, LWA_ALPHA);
    ShowWindow(g_panel, SW_SHOW);
    UpdateWindow(g_panel);
    panelMotion::Start(g_panel, true);

    SetForegroundWindow(g_panel);
    PanelRefresh();
    if (usingBaseus) { baseus::Request(-1); return; }
    LoadServiceBle();
    bool known;
    {
        std::lock_guard<std::mutex> lk(g.m);
        known = g.busy || !g.values.empty();
    }
    if (!known)
        RunBle({});   // first look at the headphone settings
}

// opens the panel on a page (0 Geral, 3 Configurações)
static void ShowPanelPage(int page)
{
    if (!g_panel)
        ShowPanel();
    panel::tab = usingBaseus ? (page == 3 ? 6 : page == 4 ? 8 : page == 1 ? 7 : 5) : page;
    PanelRefresh();
}

// ---------------------------------------------------------------- tray menu (right click)
//
// Windows 11 style flyout (like the shell's own and TranslucentTB's): rounded, themed, icon +
// label rows, highlight on hover; closes when it loses focus, on Esc or after a choice.

static HWND g_menu;
namespace trayMenu {
static ID2D1HwndRenderTarget *mrt;
static POINT mpos{ -1, -1 };
static float mscale = 1.0f;
static const float MW = 200, ROW = 36, PAD = 4;
struct Item { const char *icon; const wchar_t *label; UINT cmd; };
static const Item items[] = { { panel::ico::Settings, L"Configurações", 1 }, { panel::ico::Power, L"Sair", 2 } };
static const int N = 2;

static int ItemAt(POINT p)
{
    float x = p.x / mscale, y = p.y / mscale;
    if (x < PAD || x > MW - PAD)
        return -1;
    int i = (int)((y - PAD) / ROW);
    return y >= PAD && i >= 0 && i < N ? i : -1;
}

static void Paint(HWND h)
{
    using namespace panel;
    if (!mrt) {
        RECT c;
        GetClientRect(h, &c);
        float dpi = (float)GetDpiForWindow(h);
        mscale = dpi / 96.0f;
        f2d->CreateHwndRenderTarget(D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), dpi, dpi),
                                    D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(c.right, c.bottom)), &mrt);
        mrt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    // the panel's drawing helpers work on panel::rt / panel::mouse: lend them ours
    ID2D1HwndRenderTarget *saveRt = rt;
    POINT saveMouse = mouse;
    float saveScale = scale;
    rt = mrt;
    mouse = mpos;
    scale = mscale;
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    rt->Clear(th.dark ? Rgb(0x2C2C2C) : Rgb(0xF9F9F9));
    int hot = ItemAt(mpos);
    for (int i = 0; i < N; i++) {
        D2D1_RECT_F r = D2D1::RectF(PAD, PAD + i * ROW, MW - PAD, PAD + (i + 1) * ROW);
        if (i == hot)
            Round(r, 4, th.dark ? Rgb(0x3A3A3A) : Rgb(0xEAEAEA));
        Icon(items[i].icon, D2D1::RectF(r.left + 8, r.top, r.left + 32, r.bottom), th.text);
        Text(items[i].label, fBody, D2D1::RectF(r.left + 42, r.top, r.right - 8, r.bottom), th.text);
    }
    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        mrt->Release();
        mrt = nullptr;
    }
    rt = saveRt;
    mouse = saveMouse;
    scale = saveScale;
}

static void Choose(int i)
{
    UINT cmd = items[i].cmd;
    DestroyWindow(g_menu);
    if (cmd == 1)
        ShowPanelPage(3);
    else if (cmd == 2)
        PostMessageW(g_hwnd, WM_COMMAND, ID_EXIT, 0);
}

static LRESULT CALLBACK Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        Paint(h);
        EndPaint(h, &ps);
        FlyPainted(s_menuFly);
        return 0;
    }
    case WM_MOUSEMOVE: {
        mpos = { (short)LOWORD(lp), (short)HIWORD(lp) };
        TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, h, 0 };
        TrackMouseEvent(&t);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        mpos = { -1, -1 };
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        int i = ItemAt({ (short)LOWORD(lp), (short)HIWORD(lp) });
        if (i >= 0)
            Choose(i);
        return 0;
    }
    case WM_TIMER:
        if (wp == kFlyTimer)
            FlyApply(h, s_menuFly);
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE)
            FlyClose(h, s_menuFly);
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE && GetTickCount() > panel::pinUntil)
            FlyClose(h, s_menuFly);
        return 0;
    case WM_DESTROY:
        if (mrt) {
            mrt->Release();
            mrt = nullptr;
        }
        g_menu = nullptr;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace trayMenu

static void ShowTrayMenu()
{
    using namespace trayMenu;
    if (g_menu)
        DestroyWindow(g_menu);
    panel::Init();
    panel::LoadTheme();
    POINT cur;
    GetCursorPos(&cur);
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI *)(HMONITOR, int, UINT *, UINT *);
    if (auto fn = (GetDpiForMonitorFn)GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor"))
        fn(mon, 0, &dx, &dy);
    float s = dx / 96.0f;
    int w = (int)(MW * s), hh = (int)((N * ROW + 2 * PAD) * s);
    // above and to the left of the cursor, inside the work area (like the shell's menus)
    int x = cur.x - w, y = cur.y - hh - (int)(8 * s);
    RECT wa = mi.rcWork;
    if (x < wa.left) x = wa.left;
    if (x + w > wa.right) x = wa.right - w;
    if (y < wa.top) y = cur.y + (int)(8 * s);
    if (y + hh > wa.bottom) y = wa.bottom - hh;
    mpos = { -1, -1 };
    g_menu = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_LAYERED, L"QcyTrayMenu", L"QCY MeloBuds", WS_POPUP, x, y, w, hh, nullptr,
                             nullptr, g_inst, nullptr);
    DWORD corner = 2;   // DWMWCP_ROUND
    DwmSetWindowAttribute(g_menu, 33, &corner, sizeof(corner));
    BOOL dark = panel::th.dark;
    DwmSetWindowAttribute(g_menu, 20, &dark, sizeof(dark));
    COLORREF border = dark ? RGB(0x40, 0x40, 0x40) : RGB(0xE0, 0xE0, 0xE0);
    DwmSetWindowAttribute(g_menu, 34, &border, sizeof(border));
    FlyOpen(g_menu, s_menuFly, x, y, y + hh + (int)(8 * s), s);   // from just under itself (it opens above the cursor)
    ShowWindow(g_menu, SW_SHOW);
    SetForegroundWindow(g_menu);
}
