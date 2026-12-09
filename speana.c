#define UNICODE
#define _UNICODE
#define COBJMACROS

#include <windows.h>
#include <commdlg.h>
#include <olectl.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "msimg32.lib")

#define APP_NAME L"Speana"
#define BAND_COUNT 16
#define FFT_SIZE 2048
#define MAX_IMAGES 8
#define WM_AUDIO_STATUS (WM_APP + 1)

typedef enum {
    MODE_BARS,
    MODE_MIRROR,
    MODE_HORIZONTAL,
    MODE_LINE,
    MODE_IMAGES,
    MODE_COUNT
} VisualMode;

typedef enum {
    GRADIENT_NONE,
    GRADIENT_VERTICAL,
    GRADIENT_HORIZONTAL
} GradientMode;

static HWND g_window;
static HWND g_status;
static HWND g_mode_buttons[MODE_COUNT];
static HWND g_color_buttons[2];
static HWND g_gradient_buttons[3];
static HWND g_image_button;
static HWND g_frequency_edits[BAND_COUNT];
static HANDLE g_audio_thread;
static volatile LONG g_running;
static SRWLOCK g_audio_lock = SRWLOCK_INIT;
static float g_samples[FFT_SIZE];
static unsigned int g_sample_write;
static unsigned int g_sample_count;
static float g_levels[BAND_COUNT];
static float g_dominant_frequency = 440.0f;
static float g_frequencies[BAND_COUNT];
static VisualMode g_mode = MODE_BARS;
static GradientMode g_gradient = GRADIENT_VERTICAL;
static COLORREF g_colors[2] = { RGB(0, 230, 170), RGB(40, 100, 255) };
static COLORREF g_custom_colors[16];
static HBITMAP g_images[MAX_IMAGES];
static IPicture *g_pictures[MAX_IMAGES];
static unsigned int g_image_count;
static HFONT g_font;

static const wchar_t *g_mode_names[MODE_COUNT] = {
    L"BARS", L"MIRROR", L"HORIZ. MIRROR", L"LINE", L"IMAGES"
};
static const wchar_t *g_gradient_names[3] = {
    L"SOLID", L"VERTICAL", L"HORIZONTAL"
};

static void SetControlFont(HWND control)
{
    SendMessageW(control, WM_SETFONT, (WPARAM)g_font, TRUE);
}

static HWND AddButton(HWND parent, const wchar_t *text, int id)
{
    HWND control = CreateWindowExW(
        0, L"BUTTON", text,
        WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
        0, 0, 1, 1, parent, (HMENU)(INT_PTR)id,
        GetModuleHandleW(NULL), NULL);
    if (control)
        SetControlFont(control);
    return control;
}

static void SetStatus(const wchar_t *text)
{
    if (g_status)
        SetWindowTextW(g_status, text);
}

static void LayoutControls(HWND window)
{
    RECT client;
    GetClientRect(window, &client);
    int width = client.right - client.left;
    int height = client.bottom - client.top;
    const int margin = 28;
    int gap = 7;
    int mode_width = (width - 2 * margin - gap * (MODE_COUNT - 1)) / MODE_COUNT;
    int x = margin;

    for (int i = 0; i < MODE_COUNT; ++i) {
        MoveWindow(g_mode_buttons[i], x, 55, mode_width, 32, TRUE);
        x += mode_width + gap;
    }

    int color_width = 94;
    int small_width = 104;
    int control_gap = 8;
    x = margin;
    MoveWindow(g_color_buttons[0], x, 96, color_width, 29, TRUE);
    x += color_width + control_gap;
    MoveWindow(g_color_buttons[1], x, 96, color_width, 29, TRUE);
    x += color_width + 25;

    for (int i = 0; i < 3; ++i) {
        MoveWindow(g_gradient_buttons[i], x, 96, small_width, 29, TRUE);
        x += small_width + control_gap;
    }
    MoveWindow(g_image_button, x, 96, 124, 29, TRUE);
    MoveWindow(g_status, width - 260, 15, 232, 24, TRUE);

    int chart_left = margin;
    int chart_right = width - margin;
    int chart_width = chart_right - chart_left;
    int band_width = chart_width / BAND_COUNT;
    int edit_width = band_width > 48 ? band_width - 12 : band_width - 4;
    if (edit_width < 26)
        edit_width = 26;

    for (int i = 0; i < BAND_COUNT; ++i) {
        int center = chart_left + i * chart_width / BAND_COUNT + band_width / 2;
        MoveWindow(g_frequency_edits[i], center - edit_width / 2, 165,
                   edit_width, 25, TRUE);
    }

    (void)height;
}

static void InitializeFrequencies(void)
{
    const double low = 45.0;
    const double high = 16000.0;
    for (int i = 0; i < BAND_COUNT; ++i) {
        double position = (double)i / (BAND_COUNT - 1);
        g_frequencies[i] = (float)(low * pow(high / low, position));
    }
}

static void ReadFrequencyControls(void)
{
    float updated[BAND_COUNT];
    AcquireSRWLockShared(&g_audio_lock);
    memcpy(updated, g_frequencies, sizeof(updated));
    ReleaseSRWLockShared(&g_audio_lock);

    for (int i = 0; i < BAND_COUNT; ++i) {
        wchar_t text[32] = { 0 };
        GetWindowTextW(g_frequency_edits[i], text, (int)(sizeof(text) / sizeof(text[0])));
        wchar_t *end = NULL;
        double frequency = wcstod(text, &end);
        if (end != text && frequency >= 20.0 && frequency <= 20000.0)
            updated[i] = (float)frequency;
    }

    AcquireSRWLockExclusive(&g_audio_lock);
    memcpy(g_frequencies, updated, sizeof(updated));
    ReleaseSRWLockExclusive(&g_audio_lock);
}

static void ColorToVertex(COLORREF color, TRIVERTEX *vertex)
{
    vertex->Red = (COLOR16)(GetRValue(color) << 8);
    vertex->Green = (COLOR16)(GetGValue(color) << 8);
    vertex->Blue = (COLOR16)(GetBValue(color) << 8);
    vertex->Alpha = 0;
}

static COLORREF BlendColors(COLORREF first, COLORREF second, float amount)
{
    if (amount < 0.0f)
        amount = 0.0f;
    if (amount > 1.0f)
        amount = 1.0f;
    return RGB(
        (BYTE)(GetRValue(first) + (GetRValue(second) - GetRValue(first)) * amount),
        (BYTE)(GetGValue(first) + (GetGValue(second) - GetGValue(first)) * amount),
        (BYTE)(GetBValue(first) + (GetBValue(second) - GetBValue(first)) * amount));
}

static void DrawGradientRect(HDC dc, RECT rect, RECT chart, BOOL horizontal)
{
    if (rect.right <= rect.left || rect.bottom <= rect.top)
        return;

    TRIVERTEX vertices[2];
    GRADIENT_RECT gradient = { 0, 1 };
    if (horizontal) {
        float start = (float)(rect.left - chart.left) /
                      (float)(chart.right - chart.left);
        float end = (float)(rect.right - chart.left) /
                    (float)(chart.right - chart.left);
        vertices[0].x = rect.left;
        vertices[0].y = rect.top;
        vertices[1].x = rect.right;
        vertices[1].y = rect.bottom;
        ColorToVertex(BlendColors(g_colors[0], g_colors[1], start), &vertices[0]);
        ColorToVertex(BlendColors(g_colors[0], g_colors[1], end), &vertices[1]);
        GradientFill(dc, vertices, 2, &gradient, 1, GRADIENT_FILL_RECT_H);
    } else {
        float start = (float)(chart.bottom - rect.top) /
                      (float)(chart.bottom - chart.top);
        float end = (float)(chart.bottom - rect.bottom) /
                    (float)(chart.bottom - chart.top);
        vertices[0].x = rect.left;
        vertices[0].y = rect.top;
        vertices[1].x = rect.right;
        vertices[1].y = rect.bottom;
        ColorToVertex(BlendColors(g_colors[0], g_colors[1], start), &vertices[0]);
        ColorToVertex(BlendColors(g_colors[0], g_colors[1], end), &vertices[1]);
        GradientFill(dc, vertices, 2, &gradient, 1, GRADIENT_FILL_RECT_V);
    }
}

static void DrawBar(HDC dc, RECT rect, RECT chart)
{
    if (g_gradient == GRADIENT_NONE) {
        HBRUSH brush = CreateSolidBrush(g_colors[0]);
        FillRect(dc, &rect, brush);
        DeleteObject(brush);
    } else {
        DrawGradientRect(dc, rect, chart, g_gradient == GRADIENT_HORIZONTAL);
    }
}

static void DrawChart(HDC dc, RECT client)
{
    RECT chart = { 28, 202, client.right - 28, client.bottom - 47 };
    if (chart.right <= chart.left || chart.bottom <= chart.top)
        return;

    HBRUSH background = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(dc, &chart, background);
    DeleteObject(background);

    HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(38, 42, 44));
    HPEN old_pen = (HPEN)SelectObject(dc, grid_pen);
    for (int i = 1; i < 5; ++i) {
        int y = chart.bottom - (chart.bottom - chart.top) * i / 5;
        MoveToEx(dc, chart.left, y, NULL);
        LineTo(dc, chart.right, y);
    }
    SelectObject(dc, old_pen);
    DeleteObject(grid_pen);

    float levels[BAND_COUNT];
    float dominant_frequency;
    AcquireSRWLockShared(&g_audio_lock);
    memcpy(levels, g_levels, sizeof(levels));
    dominant_frequency = g_dominant_frequency;
    ReleaseSRWLockShared(&g_audio_lock);

    int chart_width = chart.right - chart.left;
    int chart_height = chart.bottom - chart.top;
    int cell_width = chart_width / BAND_COUNT;
    int gap = cell_width > 14 ? 5 : 2;

    if (g_mode == MODE_BARS || g_mode == MODE_MIRROR) {
        for (int i = 0; i < BAND_COUNT; ++i) {
            int left = chart.left + i * chart_width / BAND_COUNT + gap / 2;
            int right = chart.left + (i + 1) * chart_width / BAND_COUNT - gap / 2;
            int bar_height = (int)(levels[i] * (chart_height - 12));
            if (right <= left || bar_height <= 0)
                continue;
            RECT bar;
            if (g_mode == MODE_BARS) {
                bar.left = left;
                bar.right = right;
                bar.bottom = chart.bottom - 3;
                bar.top = bar.bottom - bar_height;
            } else {
                int middle = chart.top + chart_height / 2;
                bar.left = left;
                bar.right = right;
                bar.top = middle - bar_height / 2;
                bar.bottom = middle + (bar_height + 1) / 2;
            }
            DrawBar(dc, bar, chart);
        }
    } else if (g_mode == MODE_HORIZONTAL) {
        int center = chart.left + chart_width / 2;
        for (int i = 0; i < BAND_COUNT; ++i) {
            int top = chart.top + i * chart_height / BAND_COUNT + 2;
            int bottom = chart.top + (i + 1) * chart_height / BAND_COUNT - 2;
            int extent = (int)(levels[i] * (chart_width / 2 - 8));
            if (bottom <= top || extent <= 0)
                continue;
            RECT left_bar = { center - extent, top, center, bottom };
            RECT right_bar = { center, top, center + extent, bottom };
            DrawBar(dc, left_bar, chart);
            DrawBar(dc, right_bar, chart);
        }
    } else if (g_mode == MODE_LINE) {
        POINT points[BAND_COUNT];
        for (int i = 0; i < BAND_COUNT; ++i) {
            points[i].x = chart.left + i * chart_width / (BAND_COUNT - 1);
            points[i].y = chart.bottom - (int)(levels[i] * (chart_height - 8)) - 4;
        }
        for (int i = 0; i < BAND_COUNT - 1; ++i) {
            COLORREF color = g_colors[0];
            if (g_gradient != GRADIENT_NONE) {
                float position = g_gradient == GRADIENT_HORIZONTAL
                    ? (float)i / (BAND_COUNT - 1)
                    : 1.0f - (float)(points[i].y - chart.top) / chart_height;
                color = BlendColors(g_colors[0], g_colors[1], position);
            }
            HPEN line_pen = CreatePen(PS_SOLID, 2, color);
            old_pen = (HPEN)SelectObject(dc, line_pen);
            MoveToEx(dc, points[i].x, points[i].y, NULL);
            LineTo(dc, points[i + 1].x, points[i + 1].y);
            SelectObject(dc, old_pen);
            DeleteObject(line_pen);
        }
    } else if (g_mode == MODE_IMAGES) {
        if (g_image_count == 0) {
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(125, 135, 135));
            DrawTextW(dc, L"ADD UP TO 8 IMAGES TO BEGIN",
                      -1, &chart, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        } else {
            double max_frequency = 22000.0;
            double ratio = log((double)dominant_frequency / 30.0) /
                           log(max_frequency / 30.0);
            if (ratio < 0.0)
                ratio = 0.0;
            if (ratio > 1.0)
                ratio = 1.0;
            unsigned int image_index = (unsigned int)(ratio * g_image_count);
            if (image_index >= g_image_count)
                image_index = g_image_count - 1;
            HBITMAP bitmap = g_images[image_index];
            BITMAP details;
            if (GetObjectW(bitmap, sizeof(details), &details)) {
                HDC memory_dc = CreateCompatibleDC(dc);
                HBITMAP old_bitmap = (HBITMAP)SelectObject(memory_dc, bitmap);
                SetStretchBltMode(dc, HALFTONE);
                StretchBlt(dc, chart.left, chart.top, chart_width, chart_height,
                           memory_dc, 0, 0, details.bmWidth, details.bmHeight, SRCCOPY);
                SelectObject(memory_dc, old_bitmap);
                DeleteDC(memory_dc);
            }
        }
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(115, 128, 128));
    wchar_t image_label[48];
    if (g_mode == MODE_IMAGES && g_image_count > 0) {
        double ratio = log((double)dominant_frequency / 30.0) / log(22000.0 / 30.0);
        if (ratio < 0.0)
            ratio = 0.0;
        if (ratio > 1.0)
            ratio = 1.0;
        unsigned int index = (unsigned int)(ratio * g_image_count);
        if (index >= g_image_count)
            index = g_image_count - 1;
        swprintf(image_label, sizeof(image_label) / sizeof(image_label[0]),
                 L"IMAGE %02u / %02u  |  DOMINANT %.0f Hz",
                 index + 1, g_image_count, dominant_frequency);
        TextOutW(dc, chart.left, chart.bottom + 13, image_label,
                 (int)wcslen(image_label));
    } else {
        TextOutW(dc, chart.left, chart.bottom + 13, L"FREQUENCY BANDS",
                 (int)wcslen(L"FREQUENCY BANDS"));
    }
}

static void PaintWindow(HWND window)
{
    PAINTSTRUCT paint;
    HDC dc = BeginPaint(window, &paint);
    RECT client;
    GetClientRect(window, &client);

    HBRUSH background = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(dc, &client, background);
    DeleteObject(background);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(235, 239, 238));
    HFONT old_font = (HFONT)SelectObject(dc, g_font);
    TextOutW(dc, 28, 17, L"SPEANA", 6);
    SetTextColor(dc, RGB(100, 112, 112));
    TextOutW(dc, 28, 39, L"DESKTOP AUDIO / REAL-TIME SPECTRUM", 35);
    TextOutW(dc, 28, 143, L"BAND CENTER  /  Hz", 18);
    DrawChart(dc, client);
    SelectObject(dc, old_font);
    EndPaint(window, &paint);
}

static void UpdateButtonStates(void)
{
    for (int i = 0; i < MODE_COUNT; ++i)
        InvalidateRect(g_mode_buttons[i], NULL, TRUE);
    for (int i = 0; i < 3; ++i)
        InvalidateRect(g_gradient_buttons[i], NULL, TRUE);
}

static void ChoosePaletteColor(HWND window, int index)
{
    CHOOSECOLORW dialog = { 0 };
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.rgbResult = g_colors[index];
    dialog.lpCustColors = g_custom_colors;
    dialog.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&dialog)) {
        g_colors[index] = dialog.rgbResult;
        InvalidateRect(g_color_buttons[index], NULL, TRUE);
        InvalidateRect(window, NULL, TRUE);
    }
}

static BOOL LoadPictureFile(const wchar_t *path)
{
    if (g_image_count >= MAX_IMAGES)
        return FALSE;

    IPicture *picture = NULL;
    HRESULT result = OleLoadPicturePath(
        (LPOLESTR)path, NULL, 0, 0, &IID_IPicture, (void **)&picture);
    if (FAILED(result))
        return FALSE;

    OLE_HANDLE handle = 0;
    result = IPicture_get_Handle(picture, &handle);
    if (FAILED(result) || !handle) {
        IPicture_Release(picture);
        return FALSE;
    }

    HBITMAP bitmap = (HBITMAP)(ULONG_PTR)handle;
    BITMAP details;
    if (!GetObjectW(bitmap, sizeof(details), &details)) {
        IPicture_Release(picture);
        return FALSE;
    }

    g_images[g_image_count] = bitmap;
    g_pictures[g_image_count] = picture;
    ++g_image_count;
    return TRUE;
}

static unsigned int AddSelectedImages(HWND window)
{
    wchar_t filenames[32768] = { 0 };
    OPENFILENAMEW dialog = { 0 };
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = window;
    dialog.lpstrFilter =
        L"Images (*.bmp;*.jpg;*.jpeg;*.gif)\0*.bmp;*.jpg;*.jpeg;*.gif\0"
        L"All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = filenames;
    dialog.nMaxFile = (DWORD)(sizeof(filenames) / sizeof(filenames[0]));
    dialog.lpstrTitle = L"Choose up to 8 images";
    dialog.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT |
                   OFN_FILEMUSTEXIST | OFN_HIDEREADONLY;
    if (!GetOpenFileNameW(&dialog))
        return 0;

    unsigned int added = 0;
    wchar_t full_path[32768];
    wchar_t *first_end = filenames + wcslen(filenames) + 1;
    if (*first_end == L'\0') {
        added = LoadPictureFile(filenames) ? 1 : 0;
    } else {
        const wchar_t *directory = filenames;
        const wchar_t *filename = first_end;
        size_t directory_length = wcslen(directory);
        while (*filename && g_image_count < MAX_IMAGES) {
            if (directory_length + wcslen(filename) + 2 <
                sizeof(full_path) / sizeof(full_path[0])) {
                swprintf(full_path, sizeof(full_path) / sizeof(full_path[0]),
                         L"%ls\\%ls", directory, filename);
                if (LoadPictureFile(full_path))
                    ++added;
            }
            filename += wcslen(filename) + 1;
        }
    }

    if (added > 0) {
        SetStatus(L"IMAGES LOADED");
        InvalidateRect(window, NULL, TRUE);
    } else {
        SetStatus(L"NO SUPPORTED IMAGES LOADED");
    }
    return added;
}

static float DecodeSample(const BYTE *data, unsigned int frame,
                          unsigned int channel, unsigned int channels,
                          unsigned int bits, BOOL is_float)
{
    size_t index = (size_t)frame * channels + channel;
    float value = 0.0f;
    if (is_float && bits == 32) {
        value = ((const float *)data)[index];
    } else if (bits == 8) {
        value = ((float)data[index] - 128.0f) / 128.0f;
    } else if (bits == 16) {
        value = ((const int16_t *)data)[index] / 32768.0f;
    } else if (is_float && bits == 64) {
        value = (float)((const double *)data)[index];
    } else if (bits == 24) {
        const BYTE *sample = data + index * 3;
        int32_t signed_sample = (int32_t)sample[0] |
                                ((int32_t)sample[1] << 8) |
                                ((int32_t)sample[2] << 16);
        if (signed_sample & 0x00800000)
            signed_sample |= (int32_t)0xFF000000;
        value = signed_sample / 8388608.0f;
    } else if (bits == 32) {
        value = (float)((const int32_t *)data)[index] / 2147483648.0f;
    }
    if (!isfinite(value))
        value = 0.0f;
    if (value > 1.0f)
        value = 1.0f;
    if (value < -1.0f)
        value = -1.0f;
    return value;
}

static void AnalyzeAudio(float sample_rate)
{
    float real[FFT_SIZE];
    float imaginary[FFT_SIZE] = { 0 };
    float frequencies[BAND_COUNT];
    AcquireSRWLockShared(&g_audio_lock);
    if (g_sample_count < FFT_SIZE) {
        ReleaseSRWLockShared(&g_audio_lock);
        return;
    }
    unsigned int first = g_sample_write;
    for (unsigned int i = 0; i < FFT_SIZE; ++i) {
        float window = 0.5f - 0.5f * cosf(
            6.2831853071795864769f * (float)i / (FFT_SIZE - 1));
        real[i] = g_samples[(first + i) % FFT_SIZE] * window;
    }
    memcpy(frequencies, g_frequencies, sizeof(frequencies));
    ReleaseSRWLockShared(&g_audio_lock);

    for (unsigned int i = 0; i < FFT_SIZE; ++i) {
        unsigned int reversed = 0;
        for (unsigned int bit = 1, source = i; bit < FFT_SIZE; bit <<= 1) {
            reversed = (reversed << 1) | (source & 1);
            source >>= 1;
        }
        if (reversed > i) {
            float value = real[i];
            real[i] = real[reversed];
            real[reversed] = value;
        }
    }

    for (unsigned int length = 2; length <= FFT_SIZE; length <<= 1) {
        double angle = -6.2831853071795864769 / length;
        float step_real = (float)cos(angle);
        float step_imaginary = (float)sin(angle);
        for (unsigned int start = 0; start < FFT_SIZE; start += length) {
            float factor_real = 1.0f;
            float factor_imaginary = 0.0f;
            for (unsigned int offset = 0; offset < length / 2; ++offset) {
                unsigned int even = start + offset;
                unsigned int odd = even + length / 2;
                float odd_real = real[odd] * factor_real -
                                 imaginary[odd] * factor_imaginary;
                float odd_imaginary = real[odd] * factor_imaginary +
                                      imaginary[odd] * factor_real;
                real[odd] = real[even] - odd_real;
                imaginary[odd] = imaginary[even] - odd_imaginary;
                real[even] += odd_real;
                imaginary[even] += odd_imaginary;
                float next_real = factor_real * step_real -
                                  factor_imaginary * step_imaginary;
                factor_imaginary = factor_real * step_imaginary +
                                   factor_imaginary * step_real;
                factor_real = next_real;
            }
        }
    }

    float magnitudes[FFT_SIZE / 2];
    unsigned int strongest_bin = 1;
    float strongest = 0.0f;
    for (unsigned int bin = 1; bin < FFT_SIZE / 2; ++bin) {
        float magnitude = sqrtf(real[bin] * real[bin] +
                                imaginary[bin] * imaginary[bin]);
        magnitudes[bin] = magnitude * (4.0f / FFT_SIZE);
        if (magnitudes[bin] > strongest) {
            strongest = magnitudes[bin];
            strongest_bin = bin;
        }
    }

    float levels[BAND_COUNT];
    for (int band = 0; band < BAND_COUNT; ++band) {
        float center = frequencies[band];
        float low = center * 0.70710678f;
        float high = center * 1.41421356f;
        float nyquist = sample_rate * 0.5f;
        if (high > nyquist)
            high = nyquist;
        if (low < 20.0f)
            low = 20.0f;
        unsigned int first_bin = (unsigned int)(low * FFT_SIZE / sample_rate);
        unsigned int last_bin = (unsigned int)(high * FFT_SIZE / sample_rate);
        if (first_bin < 1)
            first_bin = 1;
        if (last_bin >= FFT_SIZE / 2)
            last_bin = FFT_SIZE / 2 - 1;
        float peak = 0.0f;
        for (unsigned int bin = first_bin; bin <= last_bin; ++bin) {
            if (magnitudes[bin] > peak)
                peak = magnitudes[bin];
        }
        float target = peak * 4.0f;
        if (target > 1.0f)
            target = 1.0f;
        levels[band] = target;
    }

    AcquireSRWLockExclusive(&g_audio_lock);
    g_dominant_frequency = strongest_bin * sample_rate / FFT_SIZE;
    for (int band = 0; band < BAND_COUNT; ++band)
        g_levels[band] = g_levels[band] * 0.68f + levels[band] * 0.32f;
    ReleaseSRWLockExclusive(&g_audio_lock);
}

static DWORD WINAPI AudioCaptureThread(void *unused)
{
    (void)unused;
    HRESULT result = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(result)) {
        PostMessageW(g_window, WM_AUDIO_STATUS, (WPARAM)result, 0);
        return 1;
    }

    IMMDeviceEnumerator *enumerator = NULL;
    IMMDevice *device = NULL;
    IAudioClient *audio_client = NULL;
    IAudioCaptureClient *capture_client = NULL;
    WAVEFORMATEX *format = NULL;
    BOOL com_initialized = TRUE;
    DWORD outcome = 1;

    result = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                              &IID_IMMDeviceEnumerator, (void **)&enumerator);
    if (SUCCEEDED(result))
        result = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
            enumerator, eRender, eConsole, &device);
    if (SUCCEEDED(result))
        result = IMMDevice_Activate(device, &IID_IAudioClient, CLSCTX_ALL,
                                    NULL, (void **)&audio_client);
    if (SUCCEEDED(result))
        result = IAudioClient_GetMixFormat(audio_client, &format);
    if (FAILED(result))
        goto cleanup;

    result = IAudioClient_Initialize(
        audio_client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
        10000000, 0, format, NULL);
    if (FAILED(result))
        goto cleanup;
    result = IAudioClient_GetService(audio_client, &IID_IAudioCaptureClient,
                                     (void **)&capture_client);
    if (FAILED(result))
        goto cleanup;

    result = IAudioClient_Start(audio_client);
    if (FAILED(result))
        goto cleanup;
    PostMessageW(g_window, WM_AUDIO_STATUS, 0, 0);
    outcome = 0;

    BOOL is_float = format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        WAVEFORMATEXTENSIBLE *extended = (WAVEFORMATEXTENSIBLE *)format;
        is_float = extended->SubFormat.Data1 == 3;
    }
    DWORD next_analysis = GetTickCount();
    while (InterlockedCompareExchange(&g_running, 1, 1)) {
        UINT32 packet_frames = 0;
        result = IAudioCaptureClient_GetNextPacketSize(capture_client, &packet_frames);
        if (FAILED(result)) {
            outcome = (DWORD)result;
            break;
        }
        if (packet_frames == 0) {
            Sleep(8);
            continue;
        }

        while (packet_frames > 0 &&
               InterlockedCompareExchange(&g_running, 1, 1)) {
            BYTE *data = NULL;
            UINT32 frames = 0;
            DWORD flags = 0;
            result = IAudioCaptureClient_GetBuffer(
                capture_client, &data, &frames, &flags, NULL, NULL);
            if (FAILED(result)) {
                outcome = (DWORD)result;
                break;
            }

            AcquireSRWLockExclusive(&g_audio_lock);
            for (UINT32 frame = 0; frame < frames; ++frame) {
                float sample = 0.0f;
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    for (unsigned int channel = 0;
                         channel < format->nChannels; ++channel) {
                        sample += DecodeSample(data, frame, channel,
                                               format->nChannels,
                                               format->wBitsPerSample, is_float);
                    }
                    sample /= (float)format->nChannels;
                }
                g_samples[g_sample_write] = sample;
                g_sample_write = (g_sample_write + 1) % FFT_SIZE;
                if (g_sample_count < FFT_SIZE)
                    ++g_sample_count;
            }
            ReleaseSRWLockExclusive(&g_audio_lock);

            IAudioCaptureClient_ReleaseBuffer(capture_client, frames);
            result = IAudioCaptureClient_GetNextPacketSize(
                capture_client, &packet_frames);
            if (FAILED(result)) {
                outcome = (DWORD)result;
                break;
            }
        }
        if (outcome != 0)
            break;

        DWORD now = GetTickCount();
        if ((DWORD)(now - next_analysis) >= 30) {
            AnalyzeAudio((float)format->nSamplesPerSec);
            next_analysis = now;
        }
    }

    IAudioClient_Stop(audio_client);

cleanup:
    if (FAILED(result))
        PostMessageW(g_window, WM_AUDIO_STATUS, (WPARAM)result, 0);
    if (capture_client)
        IAudioCaptureClient_Release(capture_client);
    if (audio_client)
        IAudioClient_Release(audio_client);
    if (device)
        IMMDevice_Release(device);
    if (enumerator)
        IMMDeviceEnumerator_Release(enumerator);
    if (format)
        CoTaskMemFree(format);
    if (com_initialized)
        CoUninitialize();
    return outcome;
}

static LRESULT HandleOwnerDraw(const DRAWITEMSTRUCT *item)
{
    if (!item || item->CtlType != ODT_BUTTON)
        return FALSE;
    int id = (int)item->CtlID;
    BOOL selected = FALSE;
    COLORREF border = RGB(70, 80, 80);

    if (id >= 100 && id < 100 + MODE_COUNT) {
        selected = g_mode == (VisualMode)(id - 100);
    } else if (id >= 200 && id < 203) {
        selected = g_gradient == (GradientMode)(id - 200);
    }

    if (selected)
        border = RGB(0, 210, 156);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
    HGDIOBJ old_pen = SelectObject(item->hDC, pen);
    HGDIOBJ old_brush = SelectObject(item->hDC, brush);
    Rectangle(item->hDC, item->rcItem.left, item->rcItem.top,
              item->rcItem.right, item->rcItem.bottom);
    SelectObject(item->hDC, old_pen);
    SelectObject(item->hDC, old_brush);
    DeleteObject(pen);
    DeleteObject(brush);

    wchar_t text[64];
    GetWindowTextW(item->hwndItem, text, (int)(sizeof(text) / sizeof(text[0])));
    if (id == 300 || id == 301) {
        int index = id - 300;
        HBRUSH swatch = CreateSolidBrush(g_colors[index]);
        RECT square = item->rcItem;
        square.left += 7;
        square.right = square.left + 12;
        square.top += 7;
        square.bottom = square.top + 12;
        FillRect(item->hDC, &square, swatch);
        DeleteObject(swatch);
    }
    SetBkMode(item->hDC, TRANSPARENT);
    SetTextColor(item->hDC, selected ? RGB(0, 230, 170) : RGB(205, 213, 212));
    HFONT old_font = (HFONT)SelectObject(item->hDC, g_font);
    RECT label = item->rcItem;
    if (id == 300 || id == 301)
        label.left += 18;
    DrawTextW(item->hDC, text, -1, &label,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(item->hDC, old_font);
    return TRUE;
}

static void CreateControls(HWND window)
{
    for (int i = 0; i < MODE_COUNT; ++i)
        g_mode_buttons[i] = AddButton(window, g_mode_names[i], 100 + i);
    g_color_buttons[0] = AddButton(window, L"COLOR A", 300);
    g_color_buttons[1] = AddButton(window, L"COLOR B", 301);
    for (int i = 0; i < 3; ++i)
        g_gradient_buttons[i] = AddButton(
            window, g_gradient_names[i], 200 + i);
    g_image_button = AddButton(window, L"ADD IMAGES", 400);

    for (int i = 0; i < BAND_COUNT; ++i) {
        g_frequency_edits[i] = CreateWindowExW(
            0, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_CENTER | ES_AUTOHSCROLL,
            0, 0, 1, 1, window, (HMENU)(INT_PTR)(500 + i),
            GetModuleHandleW(NULL), NULL);
        wchar_t value[24];
        swprintf(value, sizeof(value) / sizeof(value[0]), L"%.0f", g_frequencies[i]);
        SetWindowTextW(g_frequency_edits[i], value);
        SetControlFont(g_frequency_edits[i]);
    }

    g_status = CreateWindowExW(
        0, L"STATIC", L"CONNECTING TO DESKTOP AUDIO",
        WS_CHILD | WS_VISIBLE | SS_RIGHT,
        0, 0, 1, 1, window, NULL, GetModuleHandleW(NULL), NULL);
    SetControlFont(g_status);
    LayoutControls(window);
}

static LRESULT CALLBACK WindowProcedure(HWND window, UINT message,
                                        WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CREATE:
        CreateControls(window);
        SetTimer(window, 1, 33, NULL);
        return 0;
    case WM_SIZE:
        LayoutControls(window);
        InvalidateRect(window, NULL, TRUE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintWindow(window);
        return 0;
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wparam;
        SetTextColor(dc, RGB(225, 232, 230));
        SetBkColor(dc, RGB(0, 0, 0));
        static HBRUSH edit_brush;
        if (!edit_brush)
            edit_brush = CreateSolidBrush(RGB(0, 0, 0));
        return (LRESULT)edit_brush;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wparam;
        SetTextColor(dc, RGB(130, 142, 141));
        SetBkColor(dc, RGB(0, 0, 0));
        static HBRUSH static_brush;
        if (!static_brush)
            static_brush = CreateSolidBrush(RGB(0, 0, 0));
        return (LRESULT)static_brush;
    }
    case WM_DRAWITEM:
        return HandleOwnerDraw((const DRAWITEMSTRUCT *)lparam);
    case WM_TIMER:
        ReadFrequencyControls();
        InvalidateRect(window, NULL, FALSE);
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wparam);
        if (HIWORD(wparam) == BN_CLICKED) {
            if (id >= 100 && id < 100 + MODE_COUNT) {
                g_mode = (VisualMode)(id - 100);
                UpdateButtonStates();
                InvalidateRect(window, NULL, TRUE);
            } else if (id >= 200 && id < 203) {
                g_gradient = (GradientMode)(id - 200);
                UpdateButtonStates();
                InvalidateRect(window, NULL, TRUE);
            } else if (id == 300 || id == 301) {
                ChoosePaletteColor(window, id - 300);
            } else if (id == 400) {
                AddSelectedImages(window);
            }
        }
        return 0;
    }
    case WM_AUDIO_STATUS:
        if (wparam == 0) {
            SetStatus(L"LISTENING  /  SYSTEM LOOPBACK");
        } else {
            wchar_t message_text[80];
            swprintf(message_text, sizeof(message_text) / sizeof(message_text[0]),
                     L"AUDIO CAPTURE ERROR  0x%08lX", (unsigned long)wparam);
            SetStatus(message_text);
        }
        return 0;
    case WM_DESTROY:
        KillTimer(window, 1);
        InterlockedExchange(&g_running, 0);
        if (g_audio_thread) {
            WaitForSingleObject(g_audio_thread, 2500);
            CloseHandle(g_audio_thread);
            g_audio_thread = NULL;
        }
        for (unsigned int i = 0; i < g_image_count; ++i)
            IPicture_Release(g_pictures[i]);
        if (g_font)
            DeleteObject(g_font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous,
                    PWSTR command_line, int show_command)
{
    (void)previous;
    (void)command_line;
    HRESULT ole_result = OleInitialize(NULL);
    if (FAILED(ole_result))
        return 1;
    InitializeFrequencies();
    g_font = CreateFontW(
        -14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Consolas");

    WNDCLASSEXW window_class = { 0 };
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = WindowProcedure;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    window_class.lpszClassName = L"SpeanaSpectrumWindow";
    if (!RegisterClassExW(&window_class)) {
        OleUninitialize();
        return 1;
    }

    g_window = CreateWindowExW(
        0, window_class.lpszClassName, APP_NAME,
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1280, 760,
        NULL, NULL, instance, NULL);
    if (!g_window) {
        OleUninitialize();
        return 1;
    }

    ShowWindow(g_window, show_command);
    UpdateWindow(g_window);
    InterlockedExchange(&g_running, 1);
    g_audio_thread = CreateThread(NULL, 0, AudioCaptureThread, NULL, 0, NULL);
    if (!g_audio_thread)
        SetStatus(L"COULD NOT START AUDIO CAPTURE");

    MSG message;
    int result;
    while ((result = (int)GetMessageW(&message, NULL, 0, 0)) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    OleUninitialize();
    return result < 0 ? 1 : (int)message.wParam;
}
