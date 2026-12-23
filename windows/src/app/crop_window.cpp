#include "crop_window.h"

#include <windowsx.h>
#include <commctrl.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include "crop_view.h"
#include "export/exporter.h"
#include "resource.h"

namespace vbnx {
namespace {

constexpr UINT WM_APP_PREVIEW = WM_APP + 1;  // lParam: Preview*, owned by the receiver
constexpr UINT WM_APP_LAYOUT = WM_APP + 2;
constexpr wchar_t kPreviewClass[] = L"unVBN.CropPreview";
/// Pixels kept of a preview frame: enough for the window on a 4K screen.
constexpr int kMaxPreviewWidth = 3200, kMaxPreviewHeight = 1800;

struct Preview {
    size_t frame = 0;
    vbn::Image picture;         // premultiplied, reduced
    std::vector<Crop> regions;  // separate pictures in the frame, largest first
    std::string problem;
};

Preview loadPreview(const Frame& frame, size_t index) {
    Preview p;
    p.frame = index;
    try {
        const vbn::Image image = vbn::decode(loadFrame(frame));
        const double scale = std::min({1.0, double(kMaxPreviewWidth) / image.width, double(kMaxPreviewHeight) / image.height});
        p.picture = resample(image, std::max(1, int(image.width * scale)), std::max(1, int(image.height * scale)), true);
        p.regions = findRegions(image);
    } catch (const std::exception& e) {
        p.picture = {};
        p.regions.clear();
        p.problem = e.what();
    }
    return p;
}

uint32_t rgb(COLORREF c) { return uint32_t(GetRValue(c)) << 16 | uint32_t(GetGValue(c)) << 8 | GetBValue(c); }

/// Which way a control goes when the window grows.
enum Anchor { topWide, fill, bottomLeft, bottomWide, bottomRight };
const struct { int id; Anchor anchor; } kLayout[] = {
    {IDC_HINT, topWide},        {IDC_PREVIEW, fill},           {IDC_FRAME_LABEL, bottomLeft}, {IDC_FRAME, bottomWide},
    {IDC_FRAME_COUNT, bottomRight}, {IDC_X_LABEL, bottomLeft}, {IDC_X, bottomLeft},           {IDC_Y_LABEL, bottomLeft},
    {IDC_Y, bottomLeft},        {IDC_W_LABEL, bottomLeft},     {IDC_W, bottomLeft},           {IDC_H_LABEL, bottomLeft},
    {IDC_H, bottomLeft},        {IDC_FRAME_SIZE, bottomRight}, {IDC_NOTE, bottomWide},        {IDC_WHOLE, bottomLeft},
    {IDOK, bottomRight},        {IDCANCEL, bottomRight}};

size_t indexOf(int id) {
    return size_t(std::find_if(std::begin(kLayout), std::end(kLayout), [id](const auto& c) { return c.id == id; }) - std::begin(kLayout));
}

class CropWindow {
public:
    CropWindow(HINSTANCE instance, CropRequest& request)
        : instance_(instance), request_(request), whole_{0, 0, int(request.header.width), int(request.header.height)},
          draft_(request.crop.value_or(whole_)) {}

    bool run(HWND owner) {
        WNDCLASSEXW wc{sizeof wc};
        wc.lpfnWndProc = previewProc;
        wc.hInstance = instance_;
        wc.lpszClassName = kPreviewClass;
        RegisterClassExW(&wc);  // fails harmlessly the second time
        return DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_CROP), owner, dialogProc, LPARAM(this)) == IDOK;
    }

private:
    HINSTANCE instance_;
    CropRequest& request_;
    const Crop whole_;
    Crop draft_;
    HWND hwnd_ = nullptr;
    HWND view_ = nullptr;

    // Preview. One frame is decoded at a time, off the UI thread.
    std::thread loader_;
    bool loading_ = false;
    size_t wanted_ = 0;
    Preview preview_;
    std::vector<uint32_t> composed_;  // preview_.picture as shown; empty when it must be redrawn
    std::vector<uint32_t> pixels_;

    // Mouse.
    std::optional<Crop> hovered_;
    struct Drag { POINT start; Crop from; int handle; bool moved; };
    std::optional<Drag> drag_;

    // Number fields. An edit starts from the region as it was when the field got the focus, so passing through
    // "9000" on the way to "900" doesn't shrink it for good.
    std::optional<Crop> beforeTyping_;
    bool filling_ = false;

    // Layout of the dialog template, in pixels at `layoutDpi_`.
    UINT layoutDpi_ = 96;
    SIZE templateClient_{};
    RECT templateRects_[std::size(kLayout)]{};
    SIZE minimum_{};

    HWND item(int id) const { return GetDlgItem(hwnd_, id); }
    void setText(int id, const std::string& s) { SetWindowTextW(item(id), fromUtf8(s).c_str()); }
    UINT dpi() const { return GetDpiForWindow(hwnd_); }
    int scaled(int dips) const { return MulDiv(dips, int(dpi()), 96); }
    bool hasSlider() const { return request_.sequence.frames.size() > 1; }

    // MARK: dialog

    static INT_PTR CALLBACK dialogProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_INITDIALOG) {
            SetWindowLongPtrW(hwnd, DWLP_USER, lParam);
            reinterpret_cast<CropWindow*>(lParam)->init(hwnd);
            return TRUE;
        }
        auto* self = reinterpret_cast<CropWindow*>(GetWindowLongPtrW(hwnd, DWLP_USER));
        return self ? self->handle(msg, wParam, lParam) : FALSE;
    }

    void init(HWND hwnd) {
        hwnd_ = hwnd;
        view_ = item(IDC_PREVIEW);
        SetWindowLongPtrW(view_, GWLP_USERDATA, LONG_PTR(this));
        SetWindowTextW(hwnd, (L"Crop \u2014 " + fromUtf8(request_.sequence.name).wstring()).c_str());

        SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                     LPARAM(LoadImageW(instance_, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), LR_SHARED)));

        layoutDpi_ = dpi();
        RECT client, window;
        GetClientRect(hwnd, &client);
        GetWindowRect(hwnd, &window);
        templateClient_ = {client.right, client.bottom};
        minimum_ = {window.right - window.left, window.bottom - window.top};
        for (size_t i = 0; i < std::size(kLayout); ++i) {
            GetWindowRect(item(kLayout[i].id), &templateRects_[i]);
            MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&templateRects_[i]), 2);
        }

        const int frames = int(request_.sequence.frames.size());
        for (int id : {IDC_FRAME_LABEL, IDC_FRAME, IDC_FRAME_COUNT}) ShowWindow(item(id), hasSlider() ? SW_SHOW : SW_HIDE);
        SendMessageW(item(IDC_FRAME), TBM_SETRANGEMIN, FALSE, 0);
        SendMessageW(item(IDC_FRAME), TBM_SETRANGEMAX, TRUE, frames - 1);
        SendMessageW(item(IDC_FRAME), TBM_SETPAGESIZE, 0, std::max(1, frames / 20));
        // The middle frame: animations often start empty.
        wanted_ = size_t(frames) / 2;
        SendMessageW(item(IDC_FRAME), TBM_SETPOS, TRUE, LPARAM(wanted_));
        for (int id : {IDC_X, IDC_Y, IDC_W, IDC_H}) SendMessageW(item(id), EM_SETLIMITTEXT, 6, 0);
        setText(IDC_FRAME_SIZE, "Frame: " + sizeText(request_.header.width, request_.header.height));

        placeWindow();
        draftChanged();
        showFrameNumber();
        load();
    }

    /// As wide as is useful (a video wall needs the width) and as high as the frame's shape asks for, over the owner.
    void placeWindow() {
        HWND owner = GetWindow(hwnd_, GW_OWNER);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(owner ? owner : hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
        const RECT& work = monitor.rcWork;
        const int margin = scaled(40), workWidth = work.right - work.left, workHeight = work.bottom - work.top;
        const int width = std::max<int>(minimum_.cx, std::min(scaled(1240), workWidth - 2 * margin));
        const RECT preview = previewRect({templateClient_.cx + width - minimum_.cx, templateClient_.cy});
        const int wantedHeight = int(std::lround(double(preview.right - preview.left) * whole_.height / whole_.width));
        const int height = std::max<int>(minimum_.cy, std::min<int>(minimum_.cy + wantedHeight - (preview.bottom - preview.top),
                                                                   workHeight - 2 * margin));
        RECT over = work;
        if (owner) GetWindowRect(owner, &over);
        const int x = std::clamp<int>((over.left + over.right - width) / 2, work.left, std::max<int>(work.left, work.right - width));
        const int y = std::clamp<int>((over.top + over.bottom - height) / 2, work.top, std::max<int>(work.top, work.bottom - height));
        SetWindowPos(hwnd_, nullptr, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
    }

    int fromTemplate(LONG v) const { return MulDiv(v, int(dpi()), int(layoutDpi_)); }

    /// Where control `i` goes in a client area of this size.
    RECT place(size_t i, SIZE client) const {
        const RECT& t = templateRects_[i];
        RECT r{fromTemplate(t.left), fromTemplate(t.top), fromTemplate(t.right), fromTemplate(t.bottom)};
        const int dx = client.cx - fromTemplate(templateClient_.cx), dy = client.cy - fromTemplate(templateClient_.cy);
        const Anchor a = kLayout[i].anchor;
        if (a == bottomRight) r.left += dx;
        if (a != bottomLeft) r.right += dx;
        if (a != topWide) r.bottom += dy;
        if (a != topWide && a != fill) r.top += dy;
        // Without the frame slider the preview takes its row.
        if (a == fill && !hasSlider()) r.bottom += fromTemplate(templateRects_[indexOf(IDC_X_LABEL)].top - templateRects_[indexOf(IDC_FRAME_LABEL)].top);
        return r;
    }
    RECT previewRect(SIZE client) const { return place(indexOf(IDC_PREVIEW), client); }

    void layout() {
        RECT client;
        GetClientRect(hwnd_, &client);
        HDWP batch = BeginDeferWindowPos(int(std::size(kLayout)));
        for (size_t i = 0; batch && i < std::size(kLayout); ++i) {
            const RECT r = place(i, {client.right, client.bottom});
            batch = DeferWindowPos(batch, item(kLayout[i].id), nullptr, r.left, r.top, std::max<int>(0, r.right - r.left),
                                   std::max<int>(0, r.bottom - r.top), SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (batch) EndDeferWindowPos(batch);
        composed_.clear();
        // Static texts don't repaint what they uncover.
        InvalidateRect(hwnd_, nullptr, TRUE);
        InvalidateRect(view_, nullptr, FALSE);
    }

    INT_PTR handle(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) layout();
            return TRUE;
        case WM_DPICHANGED:
            // The dialog manager rescales fonts and controls first.
            PostMessageW(hwnd_, WM_APP_LAYOUT, 0, 0);
            return FALSE;
        case WM_APP_LAYOUT: layout(); return TRUE;
        case WM_GETMINMAXINFO:
            if (minimum_.cx) {
                auto* m = reinterpret_cast<MINMAXINFO*>(lParam);
                m->ptMinTrackSize = {fromTemplate(minimum_.cx), fromTemplate(minimum_.cy)};
                return TRUE;
            }
            break;
        case WM_HSCROLL:
            wanted_ = size_t(SendMessageW(item(IDC_FRAME), TBM_GETPOS, 0, 0));
            showFrameNumber();
            load();
            return TRUE;
        case WM_APP_PREVIEW: onLoaded(std::unique_ptr<Preview>(reinterpret_cast<Preview*>(lParam))); return TRUE;
        case WM_COMMAND: return command(LOWORD(wParam), HIWORD(wParam));
        case WM_DESTROY: {
            // Wait for the frame being read, then take back a result that was posted but not delivered.
            if (loader_.joinable()) loader_.join();
            MSG m;
            while (PeekMessageW(&m, hwnd_, WM_APP_PREVIEW, WM_APP_PREVIEW, PM_REMOVE)) delete reinterpret_cast<Preview*>(m.lParam);
            SetWindowLongPtrW(view_, GWLP_USERDATA, 0);
            return TRUE;
        }
        }
        return FALSE;
    }

    INT_PTR command(int id, int code) {
        switch (id) {
        case IDOK:
            request_.crop = draft_ == whole_ ? std::nullopt : std::optional<Crop>(draft_);
            EndDialog(hwnd_, IDOK);
            return TRUE;
        case IDCANCEL: EndDialog(hwnd_, IDCANCEL); return TRUE;
        case IDC_WHOLE:
            // It greys out: keep the keyboard focus on a usable control.
            SendMessageW(hwnd_, WM_NEXTDLGCTL, WPARAM(item(IDOK)), TRUE);
            select(whole_);
            return TRUE;
        case IDC_X: case IDC_Y: case IDC_W: case IDC_H:
            if (code == EN_SETFOCUS) beforeTyping_ = draft_;
            else if (code == EN_CHANGE && !filling_) typed(id);
            else if (code == EN_KILLFOCUS) { beforeTyping_.reset(); fillFields(); }
            return TRUE;
        }
        return FALSE;
    }

    // MARK: region

    void select(const Crop& c) {
        if (c == draft_) return;
        draft_ = c;
        draftChanged();
    }

    void draftChanged() {
        fillFields();
        EnableWindow(item(IDC_WHOLE), draft_ != whole_);
        showNote();
        InvalidateRect(view_, nullptr, FALSE);
    }

    /// Shows the region in the fields, except the one being typed in.
    void fillFields() {
        filling_ = true;
        const std::pair<int, int> values[] = {{IDC_X, draft_.x}, {IDC_Y, draft_.y}, {IDC_W, draft_.width}, {IDC_H, draft_.height}};
        for (auto [id, v] : values)
            if (!beforeTyping_ || GetFocus() != item(id)) setText(id, std::to_string(v));
        filling_ = false;
    }

    void typed(int id) {
        BOOL valid = FALSE;
        const int v = int(GetDlgItemInt(hwnd_, id, &valid, FALSE));
        if (!valid) return;
        const Crop from = beforeTyping_.value_or(draft_);
        select(id == IDC_X   ? withX(from, v, whole_.width)
               : id == IDC_Y ? withY(from, v, whole_.height)
               : id == IDC_W ? withWidth(from, v, whole_.width)
                             : withHeight(from, v, whole_.height));
    }

    void showNote() {
        std::string note;
        if (!preview_.problem.empty()) note = preview_.problem;
        else if (request_.format == Format::dxv && request_.header.dxt5 && !draft_.keepsBlocks(request_.header))
            note = "Off the 4-pixel grid: Resolume frames are re-encoded, with a small quality loss. Dragging snaps to the grid.";
        else if (request_.isBatch) note = "The same region is exported from every sequence.";
        setText(IDC_NOTE, note);
    }

    // MARK: preview frame

    void showFrameNumber() {
        setText(IDC_FRAME_COUNT, std::to_string(wanted_ + 1) + " / " + std::to_string(request_.sequence.frames.size()));
    }

    void load() {
        if (loading_) return;  // onLoaded goes on with the frame wanted by then
        if (loader_.joinable()) loader_.join();
        loading_ = true;
        loader_ = std::thread([hwnd = hwnd_, index = wanted_, frame = request_.sequence.frames[wanted_]] {
            auto p = std::make_unique<Preview>(loadPreview(frame, index));
            if (PostMessageW(hwnd, WM_APP_PREVIEW, 0, LPARAM(p.get()))) p.release();
        });
    }

    void onLoaded(std::unique_ptr<Preview> p) {
        loading_ = false;
        preview_ = std::move(*p);
        composed_.clear();
        hovered_.reset();
        showNote();
        InvalidateRect(view_, nullptr, FALSE);
        if (preview_.frame != wanted_) load();
    }

    // MARK: preview control

    static LRESULT CALLBACK previewProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* self = reinterpret_cast<CropWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            const POINT p{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: self->paint(); return 0;
            case WM_LBUTTONDOWN: self->press(p); return 0;
            case WM_MOUSEMOVE: self->move(p); return 0;
            case WM_LBUTTONUP: self->release(p); return 0;
            case WM_CAPTURECHANGED: self->drag_.reset(); return 0;
            case WM_MOUSELEAVE: self->hover(std::nullopt); return 0;
            case WM_SETCURSOR:
                if (LOWORD(lParam) == HTCLIENT) return TRUE;  // set by move()
                break;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    CropView cropView() const {
        RECT r;
        GetClientRect(view_, &r);
        return CropView(whole_.width, whole_.height, r.right, r.bottom);
    }

    void paint() {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(view_, &ps);
        const CropView v = cropView();
        if (composed_.size() != size_t(v.width) * v.height) composed_ = v.compose(preview_.picture, dpi() / 96.0);
        v.draw(pixels_, composed_, draft_, hovered_, dpi() / 96.0, rgb(GetSysColor(COLOR_BTNFACE)), rgb(GetSysColor(COLOR_HIGHLIGHT)));
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof info.bmiHeader;
        info.bmiHeader.biWidth = v.viewWidth;
        info.bmiHeader.biHeight = -v.viewHeight;  // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        SetDIBitsToDevice(dc, 0, 0, DWORD(v.viewWidth), DWORD(v.viewHeight), 0, 0, 0, UINT(v.viewHeight), pixels_.data(), &info, DIB_RGB_COLORS);
        EndPaint(view_, &ps);
    }

    int handleAt(const CropView& v, POINT p) const { return v.handleAt(draft_, p.x, p.y, scaled(8)); }

    void press(POINT p) {
        SetFocus(view_);  // ends typing in a field
        const CropView v = cropView();
        drag_ = Drag{p, draft_, handleAt(v, p), false};
        SetCapture(view_);
    }

    void move(POINT p) {
        const CropView v = cropView();
        if (drag_) {
            if (!drag_->moved && std::hypot(p.x - drag_->start.x, p.y - drag_->start.y) < scaled(3)) return;
            drag_->moved = true;
            hovered_.reset();
            select(v.drag(drag_->from, drag_->handle, drag_->start.x, drag_->start.y, p.x, p.y));
            return;
        }
        TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, view_, 0};
        TrackMouseEvent(&track);
        const int handle = handleAt(v, p);
        hover(handle == kNone || handle == kMove ? v.regionAt(preview_.regions, p.x, p.y) : std::nullopt);
        const wchar_t* cursor = handle == kMove                                                ? IDC_SIZEALL
                                : handle == kLeft || handle == kRight                          ? IDC_SIZEWE
                                : handle == kTop || handle == kBottom                          ? IDC_SIZENS
                                : handle == (kLeft | kTop) || handle == (kRight | kBottom)     ? IDC_SIZENWSE
                                : handle != kNone                                              ? IDC_SIZENESW
                                : hovered_                                                     ? IDC_HAND
                                                                                               : IDC_CROSS;
        SetCursor(LoadCursorW(nullptr, cursor));
    }

    /// A press that barely moved is a click: it selects the picture under the pointer.
    void release(POINT p) {
        if (!drag_) return;
        const bool click = !drag_->moved;
        const POINT start = drag_->start;
        ReleaseCapture();  // ends the drag (WM_CAPTURECHANGED)
        if (click)
            if (const auto region = cropView().regionAt(preview_.regions, start.x, start.y)) select(*region);
        move(p);
    }

    void hover(const std::optional<Crop>& region) {
        if (region == hovered_) return;
        hovered_ = region;
        InvalidateRect(view_, nullptr, FALSE);
    }
};

}  // namespace

bool showCropWindow(HINSTANCE instance, HWND owner, CropRequest& request) {
    return CropWindow(instance, request).run(owner);
}

}  // namespace vbnx
