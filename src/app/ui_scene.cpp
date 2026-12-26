#include "app/ui_scene.h"
#include "app/ui_map.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdlib>
#include <map>
#include <tuple>
#include <string_view>

namespace wlp::app::ui {
namespace {
using Microsoft::WRL::ComPtr;
using Point = D2D1_POINT_2F;
using Rect = D2D1_RECT_F;
using Color = D2D1_COLOR_F;
using namespace D2D1;

Rect Box(float x, float y, float w, float h) { return RectF(x, y, x + w, y + h); }
float W(Rect r) { return r.right - r.left; }
float H(Rect r) { return r.bottom - r.top; }
float MX(Rect r) { return (r.left + r.right) * .5f; }
float MY(Rect r) { return (r.top + r.bottom) * .5f; }
Rect Pad(Rect r, float x, float y) { return {r.left + x, r.top + y, r.right - x, r.bottom - y}; }
Rect Pad(Rect r, float n) { return Pad(r, n, n); }
Rect Move(Rect r, float x, float y) { return {r.left + x, r.top + y, r.right + x, r.bottom + y}; }
Color C(unsigned rgb, float a = 1.0f) { return ColorF(rgb, a); }
Color ColorRef(COLORREF value) {
  return ColorF(GetRValue(value) / 255.f, GetGValue(value) / 255.f, GetBValue(value) / 255.f);
}
Color Sys(int index) { return ColorRef(::GetSysColor(index)); }
Color Fade(Color c, float amount) {
  c.a *= amount;
  return c;
}
enum class Align { Left, Center, Right };
enum class Icon {
  None,
  Home,
  Picture,
  Settings,
  Keyboard,
  Shield,
  Refresh,
  Start,
  Stop,
  Focus,
  Minimize,
  Maximize,
  Restore,
  Close,
  Layout,
  Move,
  Smaller,
  Larger,
  Center,
  Fill,
  Stack,
  Pin,
  Undo,
  Volume,
  Silent,
  Cursor,
  Window,
  Back,
  Folder,
  Power,
  Display,
  Check,
  Edit,
  Info,
  Down,
  Bell,
  Advanced,
  Admin
};

std::wstring Pixels(long x, long y) { return std::to_wstring(x) + L" × " + std::to_wstring(y); }

}  // namespace

struct Scene::State {
  HDC dc = nullptr;
  HBITMAP dib = nullptr;
  HGDIOBJ old = nullptr;
  int width = 0, height = 0;
  float scale = 1;
  ComPtr<ID2D1Factory> factory;
  ComPtr<ID2D1DCRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> solid;
  ComPtr<ID2D1StrokeStyle> stroke;
  ComPtr<IDWriteFactory> type;
  ComPtr<IDWriteInlineObject> ellipsis;
  ComPtr<IWICImagingFactory> wic;
  std::map<std::tuple<float, int, bool>, ComPtr<IDWriteTextFormat>> fonts;
  std::map<GameIcon, ComPtr<ID2D1Bitmap>, std::owner_less<GameIcon>> icons;
  ComPtr<IDWriteTextFormat> wordmark[2];
  const PanelView* v = nullptr;
  const PanelLayout* l = nullptr;
  Color white{}, text{}, muted{}, quiet{}, accent{}, accent_dim{}, accent_soft{}, accent_edge{}, action{},
      action_hot{}, on_action{}, positive{}, line{}, line_strong{}, ctrl_edge{}, field_edge{}, base{},
      sidebar_bg{}, surface{}, surface_hot{}, surface_down{}, segment_bg{}, selection{}, field{}, amber{},
      danger{};
  float scroll = 0, origin = 0;
  Rect main{};
  ~State() { ClearBuffer(); }

  void ClearBuffer() {
    if (old && dc) ::SelectObject(dc, old);
    if (dib) ::DeleteObject(dib);
    if (dc) ::DeleteDC(dc);
    dc = nullptr;
    old = nullptr;
    dib = nullptr;
    width = height = 0;
  }
  RECT bound{};
  bool Prepare(int w, int h, UINT dpi, const RECT* damage) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return false;
    scale = static_cast<float>(dpi) / 96.f;
    if (!factory) {
      if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf())) ||
          FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(type.GetAddressOf()))))
        return false;
      const auto props = RenderTargetProperties(
          D2D1_RENDER_TARGET_TYPE_SOFTWARE, PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
      if (FAILED(factory->CreateDCRenderTarget(&props, &target)) ||
          FAILED(target->CreateSolidColorBrush(ColorF(0xffffff), &solid)))
        return false;
      const auto style = StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                               D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
      factory->CreateStrokeStyle(style, nullptr, 0, &stroke);
      ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    }
    if (!target || !solid || !type) return false;
    if (!dc || w != width || h != height) {
      ClearBuffer();
      dc = ::CreateCompatibleDC(nullptr);
      BITMAPINFO info{};
      info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      info.bmiHeader.biWidth = w;
      info.bmiHeader.biHeight = -h;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      void* pixels = nullptr;
      dib = ::CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
      if (!dc || !dib || !pixels) return false;
      old = ::SelectObject(dc, dib);
      if (!old) return false;
      width = w;
      height = h;
      bound = {};
    }
    const RECT bounds{0, 0, w, h};
    RECT next = bounds;
    if (damage && !::IntersectRect(&next, &bounds, damage)) next = bounds;
    if (!::EqualRect(&bound, &next)) {
      if (FAILED(target->BindDC(dc, &next))) return false;
      bound = next;
    }
    target->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
    target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return true;
  }

  ID2D1SolidColorBrush* Brush(Color c) {
    solid->SetColor(c);
    return solid.Get();
  }
  Rect R(RECT r) const {
    return RectF(r.left / scale - origin, r.top / scale, r.right / scale - origin, r.bottom / scale);
  }
  Rect Cell(int id) const {
    const Rect r = R((*l)[id]);
    return FixedControl(id) ? r : Move(r, 0, -scroll);
  }
  void Line(float x, float y, float a, float b, Color c, float t = 1.f) {
    target->DrawLine({x, y}, {a, b}, Brush(c), t, stroke.Get());
  }
  void Dot(float x, float y, float r, Color c) { target->FillEllipse(Ellipse({x, y}, r, r), Brush(c)); }
  void Circle(float x, float y, float r, Color c, float thickness) {
    target->DrawEllipse(Ellipse({x, y}, r, r), Brush(c), thickness);
  }
  void Fill(Rect r, Color c, float radius = 0) {
    if (W(r) <= 0 || H(r) <= 0 || c.a <= 0) return;
    if (radius > 0)
      target->FillRoundedRectangle(RoundedRect(r, radius, radius), Brush(c));
    else
      target->FillRectangle(r, Brush(c));
  }
  void Edge(Rect r, Color c, float radius, float t = 1.f) {
    target->DrawRoundedRectangle(RoundedRect(Pad(r, t / 2), radius, radius), Brush(c), t);
  }
  void Rule(float left, float right, float y) {
    const float top = std::round(y * scale) / scale;
    Fill(Box(left, top, right - left, 1.f / scale), line);
  }
  void Wordmark(Rect box) {
    auto& face = wordmark[l->compact ? 1 : 0];
    if (!face) {
      if (FAILED(type->CreateTextFormat(L"Georgia", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        l->compact ? 16.f : 28.f, L"en-us", &face)))
        return;
      face->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      face->SetTextAlignment(l->compact ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
      face->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    target->DrawText(L"Galatea", 7, face.Get(), box, Brush(white), D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }
  IDWriteTextFormat* Font(float size, int weight, bool latin) {
    const auto key = std::tuple{size, weight, latin};
    auto it = fonts.find(key);
    if (it != fonts.end()) return it->second.Get();
    ComPtr<IDWriteTextFormat> format;
    if (FAILED(type->CreateTextFormat(latin ? L"Segoe UI" : L"Microsoft YaHei UI", nullptr,
                                      static_cast<DWRITE_FONT_WEIGHT>(weight), DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &format)))
      return nullptr;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (!ellipsis) type->CreateEllipsisTrimmingSign(format.Get(), &ellipsis);
    const DWRITE_TRIMMING cut{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    format->SetTrimming(&cut, ellipsis.Get());
    return fonts.emplace(key, std::move(format)).first->second.Get();
  }
  void Text(std::wstring_view val, Rect r, float size, Color c, int weight = 400, Align align = Align::Left,
            bool latin = false, bool wrap = false) {
    if (val.empty() || W(r) <= 0 || H(r) <= 0) return;
    auto* format = Font(size, weight, latin);
    if (!format) return;
    format->SetTextAlignment(align == Align::Left     ? DWRITE_TEXT_ALIGNMENT_LEADING
                             : align == Align::Center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                                      : DWRITE_TEXT_ALIGNMENT_TRAILING);
    format->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    target->DrawText(val.data(), static_cast<UINT32>(val.size()), format, r, Brush(c),
                     D2D1_DRAW_TEXT_OPTIONS_CLIP);
  }
  void Clip(Rect r) { target->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED); }
  void EndClip() { target->PopAxisAlignedClip(); }
  ID2D1Bitmap* Bitmap(const GameIcon& icon) {
    if (!icon || !wic) return nullptr;
    auto [it, inserted] = icons.try_emplace(icon);
    if (inserted) {
      ComPtr<IWICBitmap> data;
      ComPtr<IWICFormatConverter> converter;
      if (SUCCEEDED(wic->CreateBitmapFromHICON(icon.get(), &data)) &&
          SUCCEEDED(wic->CreateFormatConverter(&converter)) &&
          SUCCEEDED(converter->Initialize(data.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                          nullptr, 0, WICBitmapPaletteTypeCustom)))
        target->CreateBitmapFromWicBitmap(converter.Get(), &it->second);
    }
    return it->second.Get();
  }

  void Badge(const GameRow& game, Rect r) {
    const float size = W(r);
    const float round = size * .18f;
    bool painted = false;
    if (auto* image = Bitmap(game.icon)) {
      ComPtr<ID2D1BitmapBrush> bitmap;
      if (SUCCEEDED(target->CreateBitmapBrush(image, &bitmap))) {
        const auto dip = image->GetSize();
        bitmap->SetTransform(Matrix3x2F::Scale(size / dip.width, H(r) / dip.height) *
                             Matrix3x2F::Translation(r.left, r.top));
        target->FillRoundedRectangle(RoundedRect(r, round, round), bitmap.Get());
        painted = true;
      }
    }
    if (!painted && !game.name.empty()) {
      Fill(r, v->high_contrast ? base : accent_soft, round);
      if (!v->high_contrast) Edge(r, Fade(accent_edge, .55f), round, 1.f / scale);
      const size_t glyph = IS_HIGH_SURROGATE(game.name.front()) ? 2 : 1;
      Text(std::wstring_view(game.name).substr(0, glyph), r, size * .49f,
           v->high_contrast ? white : accent_dim, 650, Align::Center);
    }
    if (v->high_contrast) Edge(r, text, round);
  }

  void Symbol(Icon kind, float x, float y, float size, Color c) {
    if (kind == Icon::None) return;
    const float k = size / 24.f;
    const float pen = std::clamp(1.82f * k, 1.22f, 2.15f);
    const auto px = [=](float a) { return x + (a - 12) * k; };
    const auto py = [=](float a) { return y + (a - 12) * k; };
    const auto draw = [&](std::initializer_list<Point> p) {
      auto prev = *p.begin();
      for (auto at = p.begin() + 1; at != p.end(); ++at) {
        Line(px(prev.x), py(prev.y), px(at->x), py(at->y), c, pen);
        prev = *at;
      }
    };
    const auto sq = [&](float a, float b, float w, float h, float radius = 2) {
      Edge(Box(px(a), py(b), w * k, h * k), c, radius * k, pen);
    };
    const auto arc = [&](float a, float b, float radius, float start, float end) {
      const int segments = 13;
      for (int i = 0; i < segments; ++i) {
        const float lo = start + (end - start) * i / segments;
        const float hi = start + (end - start) * (i + 1) / segments;
        Line(px(a + radius * std::cos(lo)), py(b + radius * std::sin(lo)), px(a + radius * std::cos(hi)),
             py(b + radius * std::sin(hi)), c, pen);
      }
    };
    switch (kind) {
      case Icon::Home:
      case Icon::Picture:
        sq(2, 3, 20, 18, 3);
        draw({{3, 17}, {9, 11}, {14, 16}, {17, 13}, {21, 17}});
        Dot(px(15.8f), py(8.1f), 1.7f * k, c);
        break;
      case Icon::Display:
      case Icon::Window:
        sq(1, 3, 22, 15, 3);
        draw({{12, 18}, {12, 21}});
        draw({{8, 21}, {16, 21}});
        break;
      case Icon::Settings:
        draw({{3, 6}, {13, 6}});
        draw({{19, 6}, {21, 6}});
        Circle(px(16), py(6), 2.8f * k, c, pen);
        draw({{3, 17}, {5, 17}});
        draw({{11, 17}, {21, 17}});
        Circle(px(8), py(17), 2.8f * k, c, pen);
        break;
      case Icon::Advanced:
        for (int i = 0; i < 8; ++i) {
          const float a = .7853982f * i;
          Line(x + 7 * k * std::cos(a), y + 7 * k * std::sin(a), x + 9.5f * k * std::cos(a),
               y + 9.5f * k * std::sin(a), c, 3.3f * k);
        }
        Circle(x, y, 7 * k, c, pen);
        Circle(x, y, 2.7f * k, c, pen);
        break;
      case Icon::Keyboard:
        sq(1, 4, 22, 16, 3);
        for (float j : {9.f, 12.f})
          for (float a : {6.f, 10.f, 14.f, 18.f}) Dot(px(a), py(j), .9f * k, c);
        draw({{8, 15.5f}, {16, 15.5f}});
        break;
      case Icon::Shield:
        draw({{3, 3}, {21, 21}});
        draw({{9, 5}, {12, 4.6f}, {16, 5.5f}, {19, 8}, {22, 12}, {19, 16}});
        draw({{5, 7}, {2, 12}, {5, 16}, {9, 19}, {13, 19.5f}, {16, 18}});
        arc(12, 12, 3.6f, 1.25f, 3.45f);
        break;
      case Icon::Refresh:
        arc(12, 12, 8, 3.3f, 5.94f);
        arc(12, 12, 8, .16f, 2.8f);
        draw({{20, 4}, {20, 9}, {15, 9}});
        draw({{4, 20}, {4, 15}, {9, 15}});
        break;
      case Icon::Start:
        draw({{6, 4}, {20, 12}, {6, 20}, {6, 4}});
        break;
      case Icon::Stop:
        Fill(Box(px(5), py(5), 14 * k, 14 * k), c, 2.7f * k);
        break;
      case Icon::Focus:
        draw({{10, 4}, {5, 4}, {3, 6}, {3, 19}, {5, 21}, {18, 21}, {20, 19}, {20, 14}});
        draw({{11, 13}, {21, 3}, {14, 3}});
        draw({{21, 3}, {21, 10}});
        break;
      case Icon::Minimize:
        draw({{5, 12}, {19, 12}});
        break;
      case Icon::Maximize:
        sq(4, 4, 16, 16, 1);
        break;
      case Icon::Restore:
        sq(3, 7, 14, 14, 1);
        draw({{7, 7}, {7, 3}, {21, 3}, {21, 17}, {17, 17}});
        break;
      case Icon::Close:
        draw({{5, 5}, {19, 19}});
        draw({{19, 5}, {5, 19}});
        break;
      case Icon::Layout:
        sq(2, 3, 20, 18, 3);
        draw({{9, 4}, {9, 20}});
        draw({{10, 12}, {20, 12}});
        break;
      case Icon::Move:
        draw({{12, 2}, {12, 22}});
        draw({{2, 12}, {22, 12}});
        draw({{9, 5}, {12, 2}, {15, 5}});
        draw({{9, 19}, {12, 22}, {15, 19}});
        draw({{5, 9}, {2, 12}, {5, 15}});
        draw({{19, 9}, {22, 12}, {19, 15}});
        break;
      case Icon::Edit:
        draw({{3, 21}, {5, 15}, {17, 3}, {21, 7}, {9, 19}, {3, 21}});
        draw({{14, 6}, {18, 10}});
        break;
      case Icon::Larger:
        draw({{12, 5}, {12, 19}});
        [[fallthrough]];
      case Icon::Smaller:
        draw({{5, 12}, {19, 12}});
        break;
      case Icon::Center:
        Circle(x, y, 7.2f * k, c, pen);
        Dot(x, y, 2 * k, c);
        draw({{12, 2}, {12, 6}});
        draw({{12, 18}, {12, 22}});
        draw({{2, 12}, {6, 12}});
        draw({{18, 12}, {22, 12}});
        break;
      case Icon::Fill:
        draw({{4, 9}, {4, 4}, {9, 4}});
        draw({{15, 4}, {20, 4}, {20, 9}});
        draw({{20, 15}, {20, 20}, {15, 20}});
        draw({{9, 20}, {4, 20}, {4, 15}});
        break;
      case Icon::Admin:
        draw({{12, 3}, {19.5f, 6}, {19.5f, 12}, {16.5f, 17.5f}, {12, 21}, {7.5f, 17.5f}, {4.5f, 12},
              {4.5f, 6}, {12, 3}});
        draw({{8.8f, 12.2f}, {11.1f, 14.5f}, {15.5f, 9.8f}});
        break;
      case Icon::Pin:
        draw({{11, 3}, {21, 13}});
        draw({{13, 5}, {7, 11}, {3, 11}, {13, 21}, {13, 17}, {19, 11}});
        draw({{8, 16}, {2, 22}});
        break;
      case Icon::Stack:
        draw({{2, 8}, {12, 3}, {22, 8}, {12, 13}, {2, 8}});
        draw({{2, 12}, {12, 17}, {22, 12}});
        draw({{2, 16}, {12, 21}, {22, 16}});
        break;
      case Icon::Undo:
        arc(12, 12, 8, -2.7f, 2.62f);
        draw({{4, 3}, {4, 9}, {10, 9}});
        break;
      case Icon::Volume:
      case Icon::Silent:
        draw({{2, 9}, {6, 9}, {11, 5}, {11, 19}, {6, 15}, {2, 15}, {2, 9}});
        if (kind == Icon::Volume) {
          arc(11, 12, 6, -.73f, .73f);
          arc(11, 12, 10, -.74f, .74f);
        } else {
          draw({{16, 9}, {22, 15}});
          draw({{22, 9}, {16, 15}});
        }
        break;
      case Icon::Cursor:
        draw({{4, 3}, {11, 21}, {13.5f, 13.5f}, {21, 11}, {4, 3}});
        draw({{14, 14}, {20, 20}});
        break;
      case Icon::Back:
        draw({{20, 12}, {4, 12}, {11, 5}});
        draw({{4, 12}, {11, 19}});
        break;
      case Icon::Folder:
        draw({{2, 7},
              {4, 5},
              {10, 5},
              {13, 8},
              {20, 8},
              {22, 10},
              {22, 18},
              {20, 20},
              {4, 20},
              {2, 18},
              {2, 7}});
        draw({{3, 11}, {21, 11}});
        break;
      case Icon::Power:
        arc(12, 12, 8, -.9f, 4.04f);
        draw({{12, 2}, {12, 12}});
        break;
      case Icon::Check:
        draw({{4, 12}, {9, 17}, {20, 6}});
        break;
      case Icon::Down:
        draw({{6, 9}, {12, 15}, {18, 9}});
        break;
      case Icon::Info:
        Circle(x, y, 9 * k, c, pen);
        Dot(x, py(8), 1.1f * k, c);
        draw({{12, 12}, {12, 16}});
        break;
      default:
        break;
    }
  }
  void Theme() {
    white = C(0xf5f6fb);
    text = ColorRef(kPanelForeground);
    muted = C(0xa1a6b9);
    quiet = C(0x9599a9);
    line = C(0xdce1f9, .12f);
    line_strong = C(0xdce1f9, .26f);
    ctrl_edge = C(0xdce1f9, .10f);
    field_edge = C(0xd7dcf3, .18f);
    base = ColorRef(kPanelBackground);
    sidebar_bg = C(0x1d1f27);
    surface = C(0x30333f);
    surface_hot = C(0x3e404d);
    surface_down = C(0x262933);
    segment_bg = C(0x191a20);
    selection = C(0x303a52);
    field = ColorRef(kFieldBackground);
    action = C(0x7aa2f7);
    action_hot = C(0x98b8ff);
    on_action = C(0x10182f);
    accent = C(0x91b4ff);
    accent_dim = C(0xc2d5ff);
    accent_soft = C(0x2d354a);
    accent_edge = C(0x4d6086);
    positive = C(0x73daca);
    amber = C(0xe0af68);
    danger = C(0xf7768e);
    if (v->high_contrast) {
      white = text = muted = quiet = positive = line = line_strong = ctrl_edge = field_edge = amber = danger =
          accent_dim = accent_edge = Sys(COLOR_WINDOWTEXT);
      base = sidebar_bg = surface = surface_hot = surface_down = segment_bg = selection = accent_soft =
          field = Sys(COLOR_WINDOW);
      accent = action = action_hot = Sys(COLOR_HOTLIGHT);
      on_action = Sys(COLOR_HIGHLIGHTTEXT);
    }
  }
  bool Hot(int id) const { return v->hover == id && (*v)[id].enabled; }
  bool Pressed(int id) const { return v->down == id && (*v)[id].enabled; }
  void Focus(int id, Rect r, float radius) {
    if (v->focus == id && (*v)[id].enabled) Edge(Pad(r, -2.f), accent, radius + 2.f, 1.8f);
  }
  void GroupLabel(Rect r, std::wstring_view label, Icon icon, Color ink, float size = 14, int weight = 500,
                  float glyph = 17) {
    if (icon == Icon::None) {
      Text(label, r, size, ink, weight, Align::Center);
      return;
    }
    const float label_width =
        std::min(std::max(0.f, W(r) - glyph - 9), size * static_cast<float>(label.size()) + 2.f);
    const float x = MX(r) - (glyph + 6 + label_width) * .5f;
    Symbol(icon, x + glyph / 2, MY(r), glyph, ink);
    Text(label, Box(x + glyph + 6, r.top, label_width + 2, H(r)), size, ink, weight, Align::Center);
  }
  enum class Style { Normal, Main, Flat, Danger, Tint };
  void Button(int id, Icon icon, Style style = Style::Normal, std::wstring_view custom = {},
              float size = 13.5f) {
    if (!l->Visible(id)) return;
    const auto& item = (*v)[id];
    const Rect r = Cell(id);
    const bool hot = Hot(id), pressed = Pressed(id);
    const bool main_action = style == Style::Main;
    const float radius = style == Style::Tint ? 6.f : 8.f;
    Color ink = item.enabled ? text : C(0x8f94a6);
    if (v->high_contrast && !item.enabled) ink = Fade(text, .55f);
    if (main_action) {
      if (v->high_contrast) {
        Fill(r, Sys(COLOR_HIGHLIGHT), radius);
        ink = Sys(COLOR_HIGHLIGHTTEXT);
      } else if (item.enabled) {
        Fill(r, pressed ? C(0x668fe6) : hot ? action_hot : action, radius);
        ink = on_action;
      } else {
        Fill(r, Fade(action, .11f), radius);
        ink = C(0x8b98b8);
      }
    } else if (style == Style::Normal) {
      if (!v->high_contrast) {
        Fill(r, !item.enabled ? C(0xd8e1f8, .05f) : pressed ? surface_down : hot ? surface_hot : surface,
             radius);
        if (item.enabled) Edge(r, hot ? line_strong : ctrl_edge, radius, 1.f / scale);
      } else {
        if (hot) {
          Fill(r, Sys(COLOR_HIGHLIGHT), radius);
          ink = Sys(COLOR_HIGHLIGHTTEXT);
        }
        Edge(r, ink, radius);
      }
    } else if (style == Style::Tint) {
      if (item.enabled) ink = accent_dim;
      if (!v->high_contrast) {
        Fill(r, !item.enabled ? C(0xd8e1f8, .05f) : pressed ? selection : hot ? C(0x36425e) : accent_soft,
             radius);
        if (item.enabled) Edge(r, hot ? accent_edge : Fade(accent_edge, .55f), radius, 1.f / scale);
      } else {
        Edge(r, ink, radius);
      }
    } else if (style == Style::Danger) {
      if (item.enabled && !v->high_contrast) ink = danger;
      if (!v->high_contrast) {
        Fill(r, !item.enabled ? C(0xd8e1f8, .05f) : pressed ? Fade(danger, .20f) : hot ? Fade(danger, .16f)
                                                                                       : Fade(danger, .09f),
             radius);
        if (item.enabled && hot) Edge(r, Fade(danger, .32f), radius, 1.f / scale);
      } else {
        Edge(r, ink, radius);
      }
    } else {
      if (item.enabled) ink = accent;
      if (hot) Fill(r, v->high_contrast ? Sys(COLOR_HIGHLIGHT) : accent_soft, radius);
      if (v->high_contrast) {
        if (hot) ink = Sys(COLOR_HIGHLIGHTTEXT);
        Edge(r, ink, radius);
      }
    }
    if (custom.empty()) custom = item.caption;
    GroupLabel(pressed ? Move(r, 0, 1) : r, custom, icon, ink, size, main_action ? 600 : 500,
               main_action ? 16.5f : 15.f);
    Focus(id, r, radius);
  }
  void IconButton(int id, Icon icon, float size = 18, bool segmented = false) {
    if (!l->Visible(id)) return;
    Rect r = Cell(id);
    const bool caption = CaptionButton(id);
    const Rect hit = segmented ? Pad(r, 3, 3) : r;
    if (Hot(id)) {
      Fill(hit,
           id == kCloseButton ? (Pressed(id) ? C(0xd81f43) : danger)
           : caption          ? (Pressed(id) ? surface : C(0x343845))
           : segmented        ? (Pressed(id) ? surface_down : C(0x3a3c48))
                              : Fade(text, Pressed(id) ? .13f : .07f),
           caption ? 0.f : 6.f);
    }
    Symbol(icon, MX(hit), MY(hit), size - (Pressed(id) ? 1.f : 0),
           Hot(id) && id == kCloseButton ? C(0xffffff)
           : Hot(id)                     ? white
           : (*v)[id].enabled            ? muted
                                         : Fade(muted, .50f));
    Focus(id, hit, 6);
  }
  void Switch(int id, Rect row) {
    const auto& item = (*v)[id];
    float t = item.checked ? 1.f : 0.f;
    if (v->animation == id) t = item.checked ? v->progress : 1 - v->progress;
    const float a = item.enabled ? 1.f : .48f;
    const Rect r = Box(row.right - 34, MY(row) - 10, 34, 20);
    const Color off = v->high_contrast ? base : Hot(id) ? C(0x5e6278) : C(0x525568);
    const Color on = v->high_contrast ? Sys(COLOR_HIGHLIGHT) : Hot(id) ? action_hot : action;
    Fill(r, Fade(off, a), 10);
    Fill(r, Fade(on, std::clamp(t, 0.f, 1.f) * a), 10);
    if (v->high_contrast) Edge(r, text, 10);
    const float cx = r.left + 10 + t * 14;
    const Color knob = v->high_contrast ? (item.checked ? Sys(COLOR_HIGHLIGHTTEXT) : text) : C(0xffffff);
    Dot(cx, MY(r), Pressed(id) ? 7.3f : 8.f, Fade(knob, a));
  }
  void Navigation(int id, Icon icon, bool active) {
    const auto r = Cell(id);
    const Rect pill = Pad(r, l->compact ? 8.f : 12.f, 2.f);
    const auto& item = (*v)[id];
    const Color ink = !item.enabled ? Fade(quiet, .65f) : active ? accent_dim : Hot(id) ? white : text;
    const Color sym = !item.enabled ? Fade(quiet, .65f) : active ? accent : Hot(id) ? accent : muted;
    if (active)
      Fill(pill, selection, 6);
    else if (Hot(id))
      Fill(pill, Fade(text, Pressed(id) ? .10f : .06f), 6);
    Symbol(icon, l->compact ? MX(pill) : pill.left + 20, MY(pill), 17.5f, sym);
    if (!l->compact) {
      Text(item.caption, Box(pill.left + 40, pill.top, W(pill) - 52, H(pill)), 13.5f, ink,
           active ? 600 : 450);
      if (id == kBossButton && !v->shortcut.empty()) {
        Text(v->shortcut, Box(pill.left + 92, pill.top, W(pill) - 104, H(pill)), 11.5f, quiet, 450,
             Align::Right, true);
      }
    }
    Focus(id, pill, 6);
  }
  void Mixer() {
    const auto area = R(l->mixer);
    if (!l->mixer_rows) return;
    const int count = static_cast<int>(v->mixer.size());
    const float stride = H(area) / l->mixer_rows;
    const bool tight = stride < 48;
    const float inset = std::round(kVolumeInset * scale) / scale;
    const UINT dpi = static_cast<UINT>(std::lround(scale * 96.f));
    Rule(-origin + (l->compact ? 12.f : 22.f), l->rail / scale - origin - (l->compact ? 12.f : 22.f),
         area.top - 2.f);
    for (int i = 0; i < l->mixer_rows; ++i) {
      const int id = kVolumeTrackbar + i;
      const int row = v->MixerRow(id);
      if (row < 0) continue;
      const auto& game = v->games[row];
      const auto bar = Cell(id);
      const float x = bar.left + inset;
      const float end = bar.right - inset;
      const float label = bar.top - (tight ? 9.f : 11.f);
      const auto level = std::to_wstring(game.volume) + L"%";
      const auto ink = game.volume == 0 ? quiet : accent;
      const Rect mute = R(MixerMuteBounds(*l, i, dpi, 0));
      if (v->hover_mute == i) Fill(mute, Fade(text, .09f), 6);
      if (l->compact) {
        Badge(game, Box(x - 2, label - 8, 16, 16));
        Text(level, Box(x + 14, label - 10, end - x - 12, 20), 11, ink, 550, Align::Right, true);
      } else {
        Symbol(game.volume ? Icon::Volume : Icon::Silent, MX(mute), MY(mute), 15.5f,
               v->hover_mute == i ? white : game.volume ? muted : quiet);
        Text(v->MixerName(row), Box(x + 24, label - 11, end - x - 70, 22), 13, text, 500);
        Text(level, Box(end - 44, label - 11, 44, 22), 13, ink, 550, Align::Right, true);
      }
      const float y = MY(bar);
      const float thumb = x + (end - x) * static_cast<float>(game.volume) / 100.f;
      Fill(Box(x, y - 1.5f, end - x, 3), v->high_contrast ? muted : line, 1.5f);
      if (game.volume > 0) Fill(Box(x, y - 1.5f, thumb - x, 3), v->high_contrast ? text : accent, 1.5f);
      Dot(thumb, y, Pressed(id) ? 4.8f : Hot(id) ? 6.5f : 5.2f, white);
      Focus(id, bar, 6);
    }
    if (count > l->mixer_rows) {
      const float unit = H(area) / count;
      Fill(Box(area.right - origin - 4, area.top + unit * v->mixer_top, 2, unit * l->mixer_rows),
           Fade(quiet, .72f), 1);
    }
  }
  void Sidebar() {
    const float boundary = l->rail / scale - origin;
    const auto rail = Box(-origin, 0, l->rail / scale, height / scale);
    Fill(rail, v->high_contrast ? base : sidebar_bg);
    Fill(Box(boundary - 1.f / scale, 0, 1.f / scale, rail.bottom), line);
    const float brand_h = l->short_rail ? (l->compact ? 22.f : 48.f) : 62.f;
    Wordmark(Box(rail.left + (l->compact ? 0 : 22), 0, l->compact ? W(rail) : W(rail) - 44, brand_h));
    if (l->compact || l->short_rail)
      IconButton(kAddGameButton, Icon::Larger, 17);
    else
      Button(kAddGameButton, Icon::Larger, Style::Tint, {}, 13.5f);
    IconButton(kRefreshButton, Icon::Refresh, 15.5f);
    const Rect list = Cell(kGamesList);
    Clip(list);
    const float rowH = l->row / scale;
    const int count = static_cast<int>(v->games.size());
    for (int i = v->top; i < count; ++i) {
      Rect item = Box(list.left, list.top + (i - v->top) * rowH, W(list), rowH);
      if (item.top >= list.bottom) break;
      const Rect pill = Pad(item, l->compact ? 6.f : 12.f, 2.f);
      const bool selected = i == v->selected && (v->page == Page::Home || v->page == Page::Profile);
      const auto& g = v->games[static_cast<size_t>(i)];
      if (selected) {
        Fill(pill, v->high_contrast ? Sys(COLOR_HIGHLIGHT) : selection, 6);
      } else if (i == v->hover_row) {
        Fill(pill, Fade(text, .06f), 6);
      }
      const float icon_x = l->compact ? MX(item) - 20 : pill.left + 10;
      const Rect thumb = Box(icon_x, MY(item) - 20, 40, 40);
      Badge(g, thumb);
      const bool active = g.state == RunState::Active;
      const Color signal = active ? positive : g.state == RunState::Offline ? quiet : accent;
      if (!l->compact) {
        const float tx = thumb.right + 12;
        const float tw = pill.right - tx - 10;
        const bool detail = !g.detail.empty() && g.detail != L"已安装" && g.detail != L"未启动";
        const Color name_ink = selected ? (v->high_contrast ? Sys(COLOR_HIGHLIGHTTEXT) : accent_dim) : text;
        const Color sub_dot = selected && v->high_contrast ? Sys(COLOR_HIGHLIGHTTEXT) : signal;
        const Color sub_ink = selected && v->high_contrast ? Sys(COLOR_HIGHLIGHTTEXT) : (active ? signal : muted);
        Text(g.name, Box(tx, MY(item) - (detail ? 22 : 12), tw, 24), 14.5f, name_ink, selected ? 600 : 500);
        if (g.state != RunState::Offline) Dot(tx + 3.4f, MY(item) + 12, 3.15f, sub_dot);
        const float offset = g.state != RunState::Offline ? 12.f : 0.f;
        if (detail) Text(g.detail, Box(tx + offset, MY(item) + 2, tw - offset, 20), 12.f, sub_ink);
      } else if (g.state != RunState::Offline) {
        Dot(thumb.right - 2, thumb.bottom - 2, 6, sidebar_bg);
        Dot(thumb.right - 2, thumb.bottom - 2, 4, signal);
      }
      if (v->focus == kGamesList && i == v->selected) Edge(pill, accent, 6, 1.5f);
    }
    EndClip();
    if (count * rowH > H(list) + 1.f) {
      const float y = list.top + v->top * H(list) / count;
      Fill(Box(boundary - 5, y, 2, H(list) * H(list) / (count * rowH)), Fade(quiet, .72f), 1);
    }
    Mixer();
    Rule(rail.left + 22, rail.right - 22,
         Cell(l->Visible(kBossButton) ? kBossButton : kShortcutsPage).top - 3);
    if (l->Visible(kBossButton)) Navigation(kBossButton, Icon::Shield, false);
    Navigation(kShortcutsPage, Icon::Keyboard, v->page == Page::Shortcuts);
    Navigation(kPreferencesPage, Icon::Advanced, v->page == Page::Preferences);
  }
  void Header() {
    if (l->Visible(kHomePage)) {
      const bool home = v->page == Page::Home;
      auto selectedTab = Cell(home ? kHomePage : kProfilePage);
      if (v->animation == kHomePage || v->animation == kProfilePage) {
        selectedTab = Move(selectedTab, (home ? 1.f : -1.f) * (1 - v->progress) * W(selectedTab), 0);
      }
      Fill(Box(selectedTab.left, selectedTab.bottom, 60, 2), accent, 1);
      for (int id : {kHomePage, kProfilePage}) {
        const bool selected = home == (id == kHomePage);
        const Rect r = Cell(id);
        if (!selected && Hot(id) && !v->high_contrast) Fill(Box(r.left, r.bottom, 60, 2), line_strong, 1);
        Text((*v)[id].caption, r, 15, selected ? accent : Hot(id) ? text : muted, selected ? 600 : 500);
        Focus(id, Box(r.left - 3, r.top + 3, 67, H(r) - 6), 6);
      }
    } else {
      const Rect body = R(l->first);
      const bool keys = v->page == Page::Shortcuts;
      const auto back = Cell(kBackButton);
      IconButton(kBackButton, Icon::Back, 21);
      Text(keys ? L"快捷键" : L"通用设置", Box(back.right + 10, back.top - 2, W(body) - 142, 40), 23, white,
           700);
    }
    const Rect min_btn = Cell(kMinimizeButton);
    if (!v->high_contrast) Fill(Box(min_btn.left, min_btn.top, 1.f / scale, H(min_btn)), line);
    IconButton(kMinimizeButton, Icon::Minimize, 15);
    IconButton(kMaximizeButton, v->maximized ? Icon::Restore : Icon::Maximize, 14);
    IconButton(kCloseButton, Icon::Close, 15);
  }
  void GameHeader() {
    const Rect r = Move(R(l->game_header), 0, -scroll);
    const bool profile = v->page == Page::Profile;
    const GameRow* game = v->selected >= 0 && v->selected < static_cast<int>(v->games.size())
                              ? &v->games[static_cast<size_t>(v->selected)]
                              : nullptr;
    const std::wstring_view name = game ? std::wstring_view(game->name) : L"选择游戏";
    const auto primary_btn = Cell(profile                    ? kChoosePath
                                  : l->Visible(kStopButton)  ? kStopButton
                                  : l->Visible(kStartButton) ? kStartButton
                                                             : kLaunchButton);
    const bool wrap = l->wrap_header;
    const auto badge = Move(R(l->game_icon), 0, -scroll);
    const float center = MY(badge);
    if (game) Badge(*game, badge);
    const float left = game ? badge.right + (wrap ? 14 : 18) : r.left;
    const float label_width = (wrap && !profile ? r.right : primary_btn.left - (wrap ? 8 : 16)) - left;
    if (profile) {
      Text(name, Box(left, center - (wrap ? 30 : 44), label_width, 34), wrap ? 21.f : 24.f, white, 700);
      const auto adapter = game ? game->adaptation : std::wstring(L"通用窗口");
      const auto status = v->configured
                              ? (label_width < 162 ? v->path_status : adapter + L"   ·   " + v->path_status)
                              : std::wstring(L"临时接管");
      Text(status, Box(left, center + (wrap ? 5 : -9), label_width, 22), 12.5f,
           v->path_missing && !v->high_contrast ? amber : accent, 500);
      const Rect path = Move(R(l->game_path), 0, -scroll);
      if (v->path.empty()) {
        Text(v->configured ? L"选择游戏的 .exe 文件" : L"点侧栏 ＋ 添加到列表", path, 13, muted);
      } else {
        const bool clickable = !v->path_missing;
        const bool hot_path = clickable && v->hover_path;
        // Let DirectWrite measure the real glyphs and retain the executable name.
        auto* font = Font(13, 400, false);
        const DWRITE_TRIMMING keep_file{DWRITE_TRIMMING_GRANULARITY_CHARACTER, L'\\', 1};
        const DWRITE_TRIMMING ordinary{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        if (font) font->SetTrimming(&keep_file, ellipsis.Get());
        Text(v->path, path, 13, hot_path ? accent : muted);
        if (font) font->SetTrimming(&ordinary, ellipsis.Get());
        if (hot_path) Fill(Box(path.left, path.bottom - 2, std::min(W(path), 140.f), 1.f), Fade(accent, .6f));
      }
      Button(kChoosePath, v->custom ? Icon::Settings : Icon::Folder, Style::Normal);
      return;
    }
    const auto mode = v->live.mode;
    const bool active = v->run == RunState::Active;
    const bool native = mode == LiveMode::Native;
    const bool editing = mode == LiveMode::Editing;
    const bool pinned = active && v->live.pinned && !native && !editing;
    const wchar_t* state = v->launching                                     ? L"正在启动"
                           : v->run == RunState::Offline && v->path_missing ? L"待设置"
                           : v->run == RunState::Offline                    ? L"未启动"
                           : v->interrupted                                 ? L"壁纸中断"
                           : v->run == RunState::Running                    ? L"运行中"
                           : v->restoring                                   ? L"正在还原"
                           : v->run == RunState::Starting                   ? L"正在接管"
                           : native                                         ? L"游戏窗口"
                           : editing                                        ? L"布局编辑中"
                           : mode == LiveMode::Unavailable                  ? L"等待画面"
                           : mode == LiveMode::Unknown                      ? L"壁纸中"
                           : pinned                                         ? L"置顶中"
                                                                            : L"壁纸运行中";
    const bool ready =
        active && !native && !editing && mode != LiveMode::Unavailable && mode != LiveMode::Unknown;
    Text(name, Box(left - 1, center - 34, label_width, 38), wrap ? 23.f : 26.f, white, 700);
    const float tag_w = static_cast<float>(std::wcslen(state)) * 13.f + 18;
    const auto tag = Box(left, center + 7, tag_w, 25);
    const Color dot = v->interrupted && !v->high_contrast ? amber
                      : ready                             ? positive
                      : v->run == RunState::Offline       ? muted
                                                          : accent;
    Dot(tag.left + 4, MY(tag), 3.6f, dot);
    Text(state, Box(tag.left + 15, tag.top, W(tag) - 14, H(tag)), 13.f, ready ? positive : text, 500);
    const auto info = Box(tag.right + 19, tag.top, label_width - tag_w - 19, H(tag));
    if (W(info) > 0) Dot(tag.right + 8, MY(tag), 1.3f, quiet);
    std::wstring_view subtitle = v->subtitle;
    if (W(info) < 164 && (active || v->run == RunState::Running)) {
      const auto sep = subtitle.find(L"·");
      if (sep != std::wstring_view::npos) subtitle.remove_prefix(sep + 1);
    }
    Text(subtitle, info, 13, muted);
    Button(kFocusButton, native ? Icon::Picture : Icon::Focus, editing ? Style::Normal : Style::Main, {},
           14.5f);
    Button(kLaunchButton, v->path.empty() || v->path_missing ? Icon::Folder : Icon::Start, Style::Main, {},
           14.5f);
    Button(kStartButton, Icon::Picture, Style::Main, {}, 14.5f);
    Button(kStopButton, Icon::Stop, Style::Normal, {}, 14.f);
  }
  void SectionTitle(Rect r, std::wstring_view title, float height_dip = 54) {
    Text(title, Box(r.left, r.top, W(r) - 120, height_dip), 15.5f, white, 650);
  }
  void Diagram() {
    const auto& snap = v->live;
    const bool valid = snap.canvas.cx > 0 && snap.canvas.cy > 0;
    const MapProjection projection((*l)[kPreviewMap], snap.canvas, static_cast<UINT>(scale * 96.f));
    const Rect screen = Move(R(projection.screen), 0, -scroll);
    Fill(screen, v->high_contrast ? base : field, 6);
    Edge(screen, Hot(kPreviewMap) ? accent : (v->high_contrast ? text : field_edge), 6, 1.f / scale);
    Focus(kPreviewMap, screen, 6);
    if (snap.has_tile && !v->high_contrast) {
      constexpr float spacing = 16;
      const Color dot = Fade(muted, .18f);
      const float x0 = MX(screen) - spacing * std::floor((W(screen) * .5f - 6) / spacing);
      const float y0 = MY(screen) - spacing * std::floor((H(screen) * .5f - 6) / spacing);
      for (float y = y0; y <= screen.bottom - 6; y += spacing)
        for (float x = x0; x <= screen.right - 6; x += spacing) Dot(x, y, .8f, dot);
    }
    if (valid && snap.has_tile) {
      const bool adjustable = (*v)[kPreviewMap].enabled;
      const auto ink = adjustable ? accent : muted;
      const Rect area = Move(R(projection.area), 0, -scroll);
      Clip(area);
      if (adjustable && (v->previewing || Hot(kPreviewMap)) && !v->high_contrast) {
        const Color guide = Fade(accent, .16f);
        Fill(Box(MX(area), area.top, 1.f / scale, H(area)), guide);
        Fill(Box(area.left, MY(area), W(area), 1.f / scale), guide);
      }
      for (const auto& peer : v->peers) {
        const Rect box = Move(R(projection.Display(peer.tile)), 0, -scroll);
        if (W(box) <= 0 || H(box) <= 0) continue;
        Fill(box, Fade(muted, v->high_contrast ? .18f : .09f));
        Edge(box, v->high_contrast ? text : line_strong, 0, 1.f);
        if (W(box) > 38 && H(box) > 20 && !peer.name.empty())
          Text(peer.name, Pad(box, 4, 2), 11.f, muted, 450, Align::Center);
      }
      const Rect tile = Move(R(projection.Display(v->previewing ? v->preview : snap.tile)), 0, -scroll);
      if (W(tile) > 0 && H(tile) > 0) {
        Fill(tile, Fade(adjustable ? action : muted, v->previewing ? .30f : .18f));
        if (adjustable && W(tile) > 34 && H(tile) > 26) Symbol(Icon::Move, MX(tile), MY(tile), 17, white);
        Edge(tile, ink, 0, 1.5f);
        if (adjustable) {
          const float half = Hot(kPreviewMap) || v->previewing ? 3.f : 2.5f;
          for (float x : {tile.left, tile.right})
            for (float y : {tile.top, tile.bottom}) {
              Fill(Box(x - half, y - half, half * 2, half * 2), white);
            }
        }
      }
      EndClip();
    } else {
      const auto note = v->run == RunState::Active
                            ? (snap.mode == LiveMode::Native ? L"切回壁纸后可调整" : L"等待画面")
                        : v->run == RunState::Starting ? L"正在同步布局"
                                                       : L"设为壁纸后可调整";
      Text(note, Pad(screen, 6), 12.5f, muted, 450, Align::Center, false, true);
    }
  }
  void Arrangement() {
    const Rect r = Move(R(l->second), 0, -scroll);
    Rule(r.left, r.right, r.top);
    const bool preview = l->Visible(kPreviewMap);
    const auto heading = !preview ? L"默认设置"
                         : !v->saved ? L"画面布局"
                         : v->run == RunState::Active ? L"壁纸布局"
                                                      : L"上次布局";
    SectionTitle(r, heading);
    if (!l->Visible(kLayoutButton)) {
      if (preview) Diagram();
      const Rect map = preview ? Cell(kPreviewMap) : Box(r.left, r.top + 54, 0, H(r) - 64);
      const auto& snap = v->live;
      const auto area = snap.tile;
      const float x = !preview ? r.left : map.right + (l->stacked ? 18.f : W(r) - 2 * W(map));
      const float w = r.right - x;
      const float mid = MY(map);
      const auto size = snap.has_tile ? Pixels(area.right - area.left, area.bottom - area.top) : L"默认";
      const auto input_label = v->default_interactive && v->default_keyboard ? L"键鼠交互"
                               : v->default_keyboard                         ? L"移入键盘"
                                                                             : L"鼠标交互";
      const auto input_state = v->default_interactive && v->default_keyboard ? L"鼠标 + 移入键盘"
                               : v->default_interactive || v->default_keyboard ? L"默认开启"
                                                                               : L"默认关闭";
      if (l->stacked && preview) {
        Text(L"壁纸尺寸", Box(x, mid - 40, w, 20), 12.5f, muted, 400, Align::Center);
        Text(size, Box(x, mid - 20, w, 26), 16.f, white, 600, Align::Center, snap.has_tile);
        const auto summary = !v->configured ? L"临时接管"
                             : v->default_interactive && v->default_keyboard ? L"默认开启键鼠交互"
                             : v->default_interactive ? L"默认开启鼠标交互"
                             : v->default_keyboard    ? L"默认开启移入键盘"
                                                      : L"默认关闭鼠标交互";
        Text(summary, Box(x, mid + 14, w, 24), 12.5f, muted, 400, Align::Center);
      } else if (!preview) {
        const float row_h = 44.f;
        float row_y = r.top + 54.f;
        const auto row_line = [&](std::wstring_view label, std::wstring_view value, bool divider) {
          if (divider) Rule(x, x + w, row_y);
          Text(label, Box(x, row_y, 88, row_h), 13.5f, muted);
          Text(value, Box(x + 92, row_y, w - 92, row_h), 14.f, text, 450, Align::Right);
          row_y += row_h;
        };
        row_line(L"显示器", v->monitor, false);
        row_line(L"游戏分辨率", v->configured && v->fullscreen ? L"显示器全分辨率" : L"保留窗口分辨率", true);
        if (v->configured) {
          row_line(input_label, input_state, true);
          row_line(L"自动接管", v->auto_attach && v->auto_takeover ? L"已开启" : L"手动", true);
        }
      } else {
        const float offset = std::clamp(H(map) / 3.4f, 36.f, 52.f);
        const auto detail = [&](float y, std::wstring_view label, std::wstring_view value,
                                bool number = false) {
          Text(label, Box(x, y - 15, 78, 30), 13.5f, muted);
          Text(value, Box(x + 80, y - 15, w - 80, 30), number ? 16.5f : 14.f, text, number ? 600 : 450,
               Align::Right, number);
        };
        detail(mid - offset, L"显示器", v->monitor);
        detail(mid, L"壁纸尺寸", size, true);
        if (v->configured) detail(mid + offset, input_label, input_state);
      }
      return;
    }
    const bool editing = v->live.mode == LiveMode::Editing;
    Button(kLayoutButton, editing ? Icon::Check : Icon::Edit, editing ? Style::Main : Style::Flat);
    const Rect minus = Cell(kSmaller), plus = Cell(kLarger);
    const Rect zoom = {minus.left, minus.top, plus.right, plus.bottom};
    Diagram();
    const auto& snap = v->live;
    std::wstring size = L"暂无布局";
    std::wstring percent = L"—";
    if (snap.has_tile) {
      const auto& area = v->previewing ? v->preview : snap.tile;
      const long w = area.right - area.left, h = area.bottom - area.top;
      size = Pixels(w, h);
      if (snap.source.cx > 0 && snap.source.cy > 0) {
        const float factor =
            std::min(static_cast<float>(w) / snap.source.cx, static_cast<float>(h) / snap.source.cy);
        wchar_t value[64]{};
        ::swprintf_s(value, L"%.0f%%", static_cast<double>(factor) * 100.);
        percent = value;
      }
    }
    const bool details = snap.has_tile;
    const auto label = L"壁纸尺寸";
    if (l->stacked) {
      Text(label, Box(zoom.left, zoom.top - 49, W(zoom), 20), 12.5f, muted, 400, Align::Center);
      Text(size, Box(zoom.left, zoom.top - 29, W(zoom), 25), details ? 16.f : 14.f, details ? white : muted,
           details ? 600 : 400, Align::Center, details);
    } else {
      const auto commands = Cell(kCenter);
      const Rect map = Cell(kPreviewMap);
      const float y = l->Visible(kRaise) ? std::max(map.top + 14.f, zoom.top - 28.f)
                                         : MY(zoom) - (MY(commands) - MY(zoom)) + 3;
      const auto row = Box(commands.left, y - 16, zoom.right - commands.left, 32);
      Text(label, row, 13.5f, muted);
      Text(size, row, details ? 17.5f : 14.f, details ? white : muted, 600, Align::Right, details);
      Text(L"画面缩放", Box(row.left, zoom.top, zoom.left - row.left, H(zoom)), 13.5f, muted);
    }
    Fill(zoom, v->high_contrast ? base : segment_bg, 8);
    Edge(zoom, v->high_contrast ? text : ctrl_edge, 8, 1.f / scale);
    IconButton(kSmaller, Icon::Smaller, 15, true);
    IconButton(kLarger, Icon::Larger, 15, true);
    Text(percent, Pad(zoom, 34, 0), 14.f, details ? white : quiet, 600, Align::Center, true);
    Button(kCenter, Icon::Center);
    Button(kFillScreen, Icon::Fill);
    Button(kRaise, Icon::Stack);
    Button(kUndo, Icon::Undo);
  }
  void QuickControls() {
    if (!l->Visible(kInteractButton)) return;
    using wlp::interaction::detail::KeyboardRoute;
    const auto input = Cell(kInteractButton);
    const auto keyboard = Cell(kKeyboardButton);
    const auto pin = Cell(kPinButton);
    Rule(input.left, pin.right, input.top - 2);
    const float mid = MY(input);
    const auto quick = [&](int id, const Rect& r, Icon icon, std::wstring_view compact,
                           std::wstring_view note, bool error = false) {
      const auto& control = (*v)[id];
      if (Hot(id) && !v->high_contrast) Fill(r, Fade(text, .04f), 6);
      const bool symbol = W(r) >= 167;
      if (symbol) Symbol(icon, r.left + 12, mid, 18.f, control.enabled ? accent : muted);
      const float x = r.left + (symbol ? 30 : 4);
      const float width = r.right - 45 - x;
      const bool two_lines = width >= 92 && !note.empty();
      const auto caption = width < 70 ? compact : std::wstring_view(control.caption);
      Text(caption, Box(x, mid - (two_lines ? 20 : 12), width, 24), 14.5f,
           error && !v->high_contrast ? danger : control.enabled ? white : muted, 600);
      if (two_lines)
        Text(note, Box(x, mid + 1, width, 19), 12.f, error && !v->high_contrast ? danger : muted);
      Switch(id, Pad(r, 4, 0));
      Focus(id, r, 6);
    };
    const auto& mouse = (*v)[kInteractButton];
    const bool editing = v->live.mode == LiveMode::Editing;
    const std::wstring_view mouse_note = editing          ? L"编辑中"
                                         : !mouse.enabled ? L"等待就绪"
                                         : !mouse.checked ? L"已暂停"
                                                          : std::wstring_view(v->interact_shortcut);
    quick(kInteractButton, input, Icon::Cursor, L"鼠标", mouse_note);
    const bool failed = v->live.keyboard == KeyboardRoute::Failed;
    const auto& pause = v->pause_keyboard_shortcut;
    const std::wstring key_note = editing ? L"编辑中"
        : failed ? L"接管失败"
        : v->live.keyboard == KeyboardRoute::Unknown ? L"等待就绪"
        : v->live.keyboard == KeyboardRoute::Suspended ? L"已暂停"
        : !(*v)[kKeyboardButton].checked ? L"移入画面时接管"
        : pause.empty() ? L"移出画面即释放"
        : pause == L"快捷键已占用" ? pause : pause + L" 全部暂停";
    quick(kKeyboardButton, keyboard, Icon::Keyboard, L"键盘", key_note, failed);
    quick(kPinButton, pin, Icon::Pin, L"置顶", v->pin_shortcut, v->pin_shortcut == L"快捷键已占用");
    const auto divider = [&](float left, float right) {
      if (!v->high_contrast && right - left >= 12) {
        const float x = std::round((left + right) * .5f * scale) / scale;
        Fill(Box(x, mid - 10, 1.f / scale, 20), line);
      }
    };
    divider(input.right, keyboard.left);
    divider(keyboard.right, pin.left);
  }
  void Configuration() {
    const auto first = Move(R(l->first), 0, -scroll);
    const auto second = Move(R(l->second), 0, -scroll);
    const auto third = Move(R(l->third), 0, -scroll);
    Rule(first.left, l->stacked ? first.right : second.right, first.top);
    if (l->stacked) Rule(second.left, second.right, second.top);
    const auto display = Cell(kMonitorCombo);
    SectionTitle(first, L"显示与窗口", 48);
    SectionTitle(second, L"启动与交互", 48);
    const bool can_pick = (*v)[kMonitorCombo].enabled;
    Fill(display,
         v->high_contrast ? base
         : !can_pick      ? C(0xd8e1f8, .05f)
         : Pressed(kMonitorCombo) ? surface_down
         : Hot(kMonitorCombo)     ? surface_hot
                                  : surface,
         8);
    if (v->high_contrast)
      Edge(display, text, 8);
    else if (can_pick)
      Edge(display, Hot(kMonitorCombo) ? line_strong : ctrl_edge, 8, 1.f / scale);
    Text(L"显示器", Box(display.left + 12, display.top, 56, H(display)), 13.f, muted);
    Text(v->monitor, Box(display.left + 68, display.top, W(display) - (can_pick ? 98 : 80), H(display)),
         13.5f, text, 500, Align::Right);
    if (can_pick) Symbol(Icon::Down, display.right - 16, MY(display), 15, Hot(kMonitorCombo) ? white : muted);
    Focus(kMonitorCombo, display, 8);
    for (int id = kFullscreenCheck; id <= kAutoLaunchCheck; ++id) {
      const auto r = Cell(id);
      const auto& ctrl = (*v)[id];
      const auto ink = ctrl.enabled ? text : quiet;
      if (Hot(id) && !v->high_contrast) Fill(Pad(r, -6, 3), Fade(text, .035f), 6);
      const auto tip = id == kAutoAttachCheck && !v->auto_takeover           ? L"需在通用设置开启自动接管"
                       : id == kInteractiveCheck && v->run == RunState::Active ? L"更改会同步到此游戏的所有窗口"
                       : id == kKeyboardCheck && v->run == RunState::Active    ? L"所有窗口生效，移出画面即释放"
                       : id == kKeyboardCheck                                  ? L"移出画面即释放键盘"
                       : id == kAutoLaunchCheck && !(*v)[kLoginCheck].checked  ? L"需开启「随 Windows 启动」"
                                                                               : nullptr;
      if (tip) {
        const float shift = H(r) < 48 ? 19.f : 21.f;
        Text(ctrl.caption, Box(r.left, MY(r) - shift, W(r) - 44, 21), 14, ink, 450);
        Text(tip, Box(r.left, MY(r) + 1.f, W(r) - 44, 18), 12.f, muted);
      } else {
        Text(ctrl.caption, Box(r.left, r.top, W(r) - 44, H(r)), 14, ink, 450);
      }
      Switch(id, r);
      Focus(id, r, 6);
    }
    if (!l->Visible(kResetLayoutButton)) return;
    Rule(third.left, third.right, third.top);
    const float label_width = Cell(kResetLayoutButton).left - third.left - 10;
    const auto hint = label_width < 220 ? L"清除已保存布局" : L"清除后，下次恢复默认位置和大小";
    Text(hint, Box(third.left, third.top, label_width, H(third)), 13.5f, muted);
    Button(kResetLayoutButton, Icon::Undo);
  }
  void Preferences() {
    const Rect r = Move(R(l->first), 0, -scroll);
    Rule(r.left, r.right, r.top);
    constexpr const wchar_t* details[] = {L"开机启动并收进托盘", L"启动后自动设为壁纸，可在游戏设置单独开关",
                                          L"仅在壁纸期间隐藏", L"其他程序发声时降低游戏音量，安静后恢复",
                                          L"完全遮挡时暂停捕获，游戏继续运行"};
    for (int id = kLoginCheck; id <= kEcoCheck; ++id) {
      const auto row = Cell(id);
      const auto& ctrl = (*v)[id];
      const auto i = static_cast<size_t>(id - kLoginCheck);
      if (i > 0) Rule(row.left, row.right, row.top);
      if (Hot(id) && !v->high_contrast) Fill(Pad(row, -6, 4), Fade(text, .035f), 6);
      Text(ctrl.caption, Box(row.left, MY(row) - 24, W(row) - 48, 24), 14.5f, white, 600);
      Text(details[i], Box(row.left, MY(row) + 2, W(row) - 48, 20), 12.5f, muted);
      Switch(id, row);
      Focus(id, row, 6);
    }
    Button(kFolderButton, Icon::Folder);
    Button(kAdminTaskButton, Icon::Admin);
    Button(kExitButton, Icon::Power, Style::Danger);
  }
  void Shortcuts(const PanelScroll& bar) {
    const Rect r = Move(R(l->first), 0, -scroll);
    Rule(r.left, r.right, r.top);
    constexpr const wchar_t* names[] = {L"老板键",       L"编辑布局",     L"切回游戏窗口",
                                        L"开关鼠标交互", L"置顶当前游戏", L"置顶全部游戏", L"暂停全部键盘接管"};
    constexpr Icon symbols[] = {Icon::Shield, Icon::Layout, Icon::Focus,
                                Icon::Cursor, Icon::Pin,    Icon::Stack, Icon::Keyboard};
    const bool narrow = W(r) < 588;
    constexpr int rows = kPauseKeyboardHotkeyEdit - kBossHotkeyEdit + 1;
    static_assert(std::size(names) == rows && std::size(symbols) == rows);
    const float row_h = (H(r) - 16) / rows;
    for (int i = 0; i < rows; ++i) {
      const int id = kBossHotkeyEdit + i;
      if (!ShortcutFits(*l, id, v->scroll_y, bar.bottom)) continue;
      const auto edit = Cell(id);
      const float y = r.top + 8 + i * row_h;
      const float x = r.left;
      const float cy = narrow ? y + row_h * .23f : y + row_h / 2;
      if (i > 0 && !narrow) Rule(x, r.right, y);
      Symbol(symbols[i], x + 11, cy, 18, accent);
      const float tw = (narrow ? r.right - 14 : edit.left - 14) - (x + 37);
      Text(names[i], Box(x + 37, cy - 14, tw, 28), 14.5f, white, 600);
      const int record = kRecordBoss + i;
      Button(record, Icon::None, v->recording == record ? Style::Main : Style::Normal);
      const Rect well = Box(edit.left, edit.top - 6, W(edit), H(edit) + 12);
      const bool focused = v->focus == id;
      if (focused && !v->high_contrast) Edge(Pad(well, -2.5f), Fade(action, .18f), 10.5f, 3.f);
      Fill(well, v->high_contrast ? base : field, 8);
      const Color border = focused ? accent : Hot(id) ? line_strong : field_edge;
      Edge(well, v->high_contrast ? text : border, 8, focused ? 1.5f : 1.f / scale);
      // EDIT owns its caret, selection and text. The offscreen fixture also
      // composites native children before it exports the frame.
    }
    Button(kDefaultHotkeys, Icon::Undo);
    Button(kSaveSettingsButton, Icon::Check, Style::Main);
  }
  void Footer(const PanelScroll& bar) {
    auto r = Move(R(l->footer), 0, -scroll);
    if (bar.bottom < height) {
      r.top = bar.bottom / scale;
      r.bottom = height / scale;
    }
    const bool home = v->page == Page::Home;
    const bool editing = home && l->Visible(kLayoutButton);
    if (home && !editing && v->note.empty()) return;
    if (bar.bottom < height || home || v->page == Page::Profile) Rule(r.left, r.right, r.top);
    if (editing && !v->error && (v->previewing || Hot(kPreviewMap))) {
      const auto tip = v->previewing ? L"松开应用 · Esc 取消" : L"拖动移位 · 拖角或滚轮缩放 · 方向键微调";
      Symbol(Icon::Move, r.left + 11, MY(r), 17, accent);
      Text(tip, Box(r.left + 30, r.top, W(r) - 40, H(r)), 12.5f, text, 400, Align::Left, false, true);
      return;
    }
    const bool message = !v->note.empty();
    if (v->recording) {
      const auto tip =
          v->recording == kRecordBoss ? L"按下组合键、鼠标侧键或滚轮 · Esc 取消" : L"按下组合键 · Esc 取消";
      Text(tip, Pad(r, 5, 0), 13.f, accent, 500, Align::Left, false, true);
      return;
    }
    if (message) {
      const Color ink = v->error && !v->high_contrast ? danger : text;
      Symbol(v->error      ? Icon::Info
             : v->scanning ? Icon::Refresh
                           : Icon::Check,
             r.left + 14, MY(r), 17,
             v->error      ? ink
             : v->scanning ? accent
                           : positive);
      Text(v->note, Pad(Move(r, 15, 0), 16, 4), 13, ink, 450, Align::Left, false, true);
      return;
    }
    if (editing && v->live.mode == LiveMode::Editing) {
      Symbol(Icon::Move, r.left + 11, MY(r), 17, accent);
      Text(L"在桌面拖动画面移动，拖边角缩放", Box(r.left + 30, r.top, W(r) - 36, H(r)), 12.5f, muted);
      return;
    }
    if (editing && W(r) >= 480) {
      const float y = MY(r);
      Symbol(Icon::Keyboard, r.left + 10, y, 18, quiet);
      Text(L"Alt + 拖动", Box(r.left + 32, y - 13, 68, 26), 12.5f, text, 600);
      Text(L"移动", Box(r.left + 102, y - 13, 36, 26), 12.5f, muted);
      Text(L"Alt + 滚轮 / 双指", Box(r.left + 156, y - 13, 112, 26), 12.5f, text, 600);
      Text(L"缩放", Box(r.left + 270, y - 13, 36, 26), 12.5f, muted);
      return;
    }
    const auto tip = v->page == Page::Profile       ? L"设置自动保存，显示选项下次设为壁纸生效"
                     : v->page == Page::Shortcuts   ? (v->shortcuts_dirty ? L"有未保存的修改，清空可停用对应快捷键"
                                                                                  : L"清空可停用对应快捷键，保存后立即生效")
                     : v->page == Page::Preferences ? L"关闭窗口收进托盘，退出会还原全部游戏"
                                                    : L"按住 Alt 拖动移位，滚轮或双指缩放";
    Symbol(Icon::Info, r.left + 11, MY(r), 15.5f, quiet);
    const bool version = v->page == Page::Preferences && W(r) > 500;
    Text(tip, Box(r.left + 28, r.top, W(r) - (version ? 104 : 35), H(r)), 12.5f, muted, 400, Align::Left,
         false, true);
    if (version) Text(v->version, r, 12.f, quiet, 500, Align::Right, true);
  }
  bool Draw(const PanelLayout& layout, const PanelView& view, UINT dpi, const RECT* damage) {
    v = &view;
    l = &layout;
    if (!dc || width != v->width || height != v->height || scale != static_cast<float>(dpi) / 96.f)
      damage = nullptr;
    if (!Prepare(v->width, v->height, dpi, damage)) return false;
    origin = v->scroll_x / scale;
    scroll = v->scroll_y / scale;
    std::erase_if(icons, [&](const auto& item) {
      return std::none_of(v->games.begin(), v->games.end(),
                          [&](const auto& g) { return g.icon == item.first; });
    });
    Theme();
    const Rect bounds = Box(0, 0, width / scale, height / scale);
    main = RectF(l->rail / scale - origin, 0, bounds.right, bounds.bottom);
    target->BeginDraw();
    target->SetTransform(Matrix3x2F::Translation(-bound.left / scale, -bound.top / scale));
    target->Clear(base);
    const float header = FixedHeader(*l) / scale;
    const auto touches = [&](RECT content) {
      RECT common{};
      ::OffsetRect(&content, -v->scroll_x, -v->scroll_y);
      return !damage || ::IntersectRect(&common, &content, damage);
    };
    if (!damage || damage->left < l->rail - v->scroll_x) Sidebar();
    if (!damage || damage->top < FixedHeader(*l)) Header();
    const PanelScroll bar = MeasureScroll(*l, width, height, dpi, v->scroll_y);
    Clip({main.left, header, bounds.right, bar.bottom / scale});
    switch (v->page) {
      case Page::Home:
        if (touches(l->game_header)) GameHeader();
        if (touches(l->first)) QuickControls();
        if (touches(l->second)) Arrangement();
        break;
      case Page::Profile:
        GameHeader();
        Configuration();
        break;
      case Page::Shortcuts:
        Shortcuts(bar);
        break;
      case Page::Preferences:
        Preferences();
        break;
    }
    EndClip();
    if (!::IsRectEmpty(&bar.thumb)) {
      const auto center = (bar.thumb.left + bar.thumb.right) / (2.f * scale);
      const float thick = v->high_contrast ? 6.f : 4.f;
      Fill({center - thick / 2, bar.thumb.top / scale, center + thick / 2, bar.thumb.bottom / scale},
           v->high_contrast ? text : Fade(quiet, .68f), thick / 2);
    }
    if (bar.bottom < height || touches(l->footer)) Footer(bar);
    return SUCCEEDED(target->EndDraw());
  }
};

Scene::Scene() = default;
Scene::~Scene() = default;
void Scene::Release() { state_.reset(); }
HDC Scene::Frame() const { return state_ ? state_->dc : nullptr; }
bool Scene::Render(const PanelLayout& layout, const PanelView& view, UINT dpi, const RECT* damage) {
  if (!state_) state_ = std::make_unique<State>();
  if (state_->Draw(layout, view, dpi, damage)) return true;
  Release();
  return false;
}
}  // namespace wlp::app::ui
