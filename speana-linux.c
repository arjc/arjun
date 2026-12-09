#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pulse/error.h>
#include <pulse/simple.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define BAND_COUNT 16
#define FFT_SIZE 2048
#define MAX_IMAGES 8
#define MAX_IMAGE_PIXELS 4000000U
#define MAX_TERMINAL_COLUMNS 300
#define MAX_TERMINAL_ROWS 100
#define READ_FRAMES 256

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

typedef struct {
    unsigned char red;
    unsigned char green;
    unsigned char blue;
} Color;

typedef struct {
    unsigned int width;
    unsigned int height;
    unsigned char *pixels;
    char *path;
} Image;

static float g_samples[FFT_SIZE];
static unsigned int g_sample_write;
static unsigned int g_sample_count;
static float g_levels[BAND_COUNT];
static float g_frequencies[BAND_COUNT];
static float g_dominant_frequency = 440.0f;
static Color g_colors[2] = { { 0, 230, 170 }, { 40, 100, 255 } };
static VisualMode g_mode = MODE_BARS;
static GradientMode g_gradient = GRADIENT_VERTICAL;
static unsigned int g_selected_band;
static Image g_images[MAX_IMAGES];
static unsigned int g_image_count;
static struct termios g_original_terminal;
static int g_terminal_ready;
static volatile sig_atomic_t g_interrupted;

static const char *g_mode_names[MODE_COUNT] = {
    "BARS", "MIRROR", "HORIZ. MIRROR", "LINE", "IMAGES"
};
static const char *g_gradient_names[3] = {
    "SOLID", "VERTICAL", "HORIZONTAL"
};

static void handle_signal(int signal_number)
{
    (void)signal_number;
    g_interrupted = 1;
}

static void restore_terminal(void)
{
    if (g_terminal_ready) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_original_terminal);
        printf("\033[0m\033[?25h\033[?1049l");
        fflush(stdout);
        g_terminal_ready = 0;
    }
}

static int enable_terminal(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "Speana needs an interactive terminal.\n");
        return 0;
    }
    if (tcgetattr(STDIN_FILENO, &g_original_terminal) != 0) {
        perror("tcgetattr");
        return 0;
    }

    struct termios raw = g_original_terminal;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        perror("tcsetattr");
        return 0;
    }

    g_terminal_ready = 1;
    printf("\033[?1049h\033[?25l\033[2J\033[H");
    fflush(stdout);
    return 1;
}

static uint64_t monotonic_milliseconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000U + (uint64_t)now.tv_nsec / 1000000U;
}

static int parse_color(const char *text, Color *color)
{
    if (*text == '#')
        ++text;
    if (strlen(text) != 6)
        return 0;
    char *end = NULL;
    unsigned long value = strtoul(text, &end, 16);
    if (end != text + 6 || *end != '\0')
        return 0;
    color->red = (unsigned char)((value >> 16) & 0xFF);
    color->green = (unsigned char)((value >> 8) & 0xFF);
    color->blue = (unsigned char)(value & 0xFF);
    return 1;
}

static Color blend_colors(Color first, Color second, float amount)
{
    if (amount < 0.0f)
        amount = 0.0f;
    if (amount > 1.0f)
        amount = 1.0f;
    Color result;
    result.red = (unsigned char)(first.red + (second.red - first.red) * amount);
    result.green = (unsigned char)(first.green + (second.green - first.green) * amount);
    result.blue = (unsigned char)(first.blue + (second.blue - first.blue) * amount);
    return result;
}

static int read_ppm_token(FILE *file, char *token, size_t capacity)
{
    int character;
    do {
        character = fgetc(file);
        if (character == '#') {
            while (character != '\n' && character != EOF)
                character = fgetc(file);
        }
    } while (character != EOF && (character == '#' || character == ' ' ||
             character == '\t' || character == '\r' || character == '\n'));

    if (character == EOF)
        return 0;

    size_t length = 0;
    do {
        if (length + 1 >= capacity)
            return 0;
        token[length++] = (char)character;
        character = fgetc(file);
    } while (character != EOF && character != ' ' && character != '\t' &&
             character != '\r' && character != '\n');
    token[length] = '\0';
    if (character == '\r') {
        int following = fgetc(file);
        if (following != '\n' && following != EOF)
            ungetc(following, file);
    }
    return 1;
}

static int read_ppm_number(FILE *file, unsigned int *value)
{
    char token[32];
    if (!read_ppm_token(file, token, sizeof(token)))
        return 0;
    char *end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(token, &end, 10);
    if (errno || end == token || *end != '\0' || parsed > UINT32_MAX)
        return 0;
    *value = (unsigned int)parsed;
    return 1;
}

static int load_ppm(const char *path, Image *image)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        fprintf(stderr, "Cannot open image '%s': %s\n", path, strerror(errno));
        return 0;
    }

    char format[8];
    unsigned int width, height, maximum;
    if (!read_ppm_token(file, format, sizeof(format)) ||
        (strcmp(format, "P6") != 0 && strcmp(format, "P3") != 0) ||
        !read_ppm_number(file, &width) ||
        !read_ppm_number(file, &height) ||
        !read_ppm_number(file, &maximum) ||
        width == 0 || height == 0 || maximum == 0 || maximum > 255 ||
        (uint64_t)width * height > MAX_IMAGE_PIXELS) {
        fprintf(stderr, "Unsupported or invalid PPM image: %s\n", path);
        fclose(file);
        return 0;
    }

    size_t byte_count = (size_t)width * height * 3;
    unsigned char *pixels = (unsigned char *)malloc(byte_count);
    char *path_copy = strdup(path);
    if (!pixels || !path_copy) {
        fprintf(stderr, "Not enough memory to load image: %s\n", path);
        free(pixels);
        free(path_copy);
        fclose(file);
        return 0;
    }

    int valid = 1;
    if (strcmp(format, "P6") == 0) {
        valid = fread(pixels, 1, byte_count, file) == byte_count;
        if (valid && maximum != 255) {
            for (size_t i = 0; i < byte_count; ++i)
                pixels[i] = (unsigned char)((unsigned int)pixels[i] * 255 / maximum);
        }
    } else {
        for (size_t i = 0; i < byte_count; ++i) {
            unsigned int component;
            if (!read_ppm_number(file, &component) || component > maximum) {
                valid = 0;
                break;
            }
            pixels[i] = (unsigned char)(component * 255 / maximum);
        }
    }
    fclose(file);
    if (!valid) {
        fprintf(stderr, "Truncated or invalid PPM image: %s\n", path);
        free(pixels);
        free(path_copy);
        return 0;
    }

    image->width = width;
    image->height = height;
    image->pixels = pixels;
    image->path = path_copy;
    return 1;
}

static void release_images(void)
{
    for (unsigned int i = 0; i < g_image_count; ++i) {
        free(g_images[i].pixels);
        free(g_images[i].path);
    }
    g_image_count = 0;
}

static int parse_band_option(const char *argument)
{
    char *separator = strchr(argument, '=');
    if (!separator)
        return 0;
    char index_text[16];
    size_t index_length = (size_t)(separator - argument);
    if (index_length == 0 || index_length >= sizeof(index_text))
        return 0;
    memcpy(index_text, argument, index_length);
    index_text[index_length] = '\0';

    char *index_end = NULL;
    char *frequency_end = NULL;
    long index = strtol(index_text, &index_end, 10);
    double frequency = strtod(separator + 1, &frequency_end);
    if (*index_end != '\0' || index < 0 || index >= BAND_COUNT ||
        frequency_end == separator + 1 || *frequency_end != '\0' ||
        !isfinite(frequency) || frequency < 20.0 || frequency > 20000.0)
        return 0;
    g_frequencies[index] = (float)frequency;
    return 1;
}

static void print_usage(const char *program)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  --source NAME          PulseAudio/PipeWire source (default: monitor)\n"
        "  --band N=HZ            Set a band center, N is 0..15 (repeatable)\n"
        "  --mode NAME            bars, mirror, horizontal, line, or image\n"
        "  --color RRGGBB         Set the first color\n"
        "  --color2 RRGGBB        Set the second color\n"
        "  --gradient NAME        none, vertical, or horizontal\n"
        "  --image FILE.ppm       Add a P3/P6 image (up to 8, repeatable)\n"
        "  --help                 Show this help\n",
        program);
}

static int parse_options(int argc, char **argv, const char **source)
{
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 2;
        } else if (strcmp(argv[i], "--source") == 0 && i + 1 < argc) {
            *source = argv[++i];
        } else if (strcmp(argv[i], "--band") == 0 && i + 1 < argc) {
            if (!parse_band_option(argv[++i])) {
                fprintf(stderr, "Invalid band setting: %s\n", argv[i]);
                return 0;
            }
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *name = argv[++i];
            int found = 0;
            for (int mode = 0; mode < MODE_COUNT; ++mode) {
                const char *option = mode == MODE_HORIZONTAL ? "horizontal" :
                                     mode == MODE_IMAGES ? "image" :
                                     mode == MODE_MIRROR ? "mirror" :
                                     mode == MODE_LINE ? "line" : "bars";
                if (strcmp(name, option) == 0) {
                    g_mode = (VisualMode)mode;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                fprintf(stderr, "Unknown mode: %s\n", name);
                return 0;
            }
        } else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) {
            if (!parse_color(argv[++i], &g_colors[0])) {
                fprintf(stderr, "Color must be a six-digit RGB value.\n");
                return 0;
            }
        } else if (strcmp(argv[i], "--color2") == 0 && i + 1 < argc) {
            if (!parse_color(argv[++i], &g_colors[1])) {
                fprintf(stderr, "Color must be a six-digit RGB value.\n");
                return 0;
            }
        } else if (strcmp(argv[i], "--gradient") == 0 && i + 1 < argc) {
            const char *name = argv[++i];
            if (strcmp(name, "none") == 0)
                g_gradient = GRADIENT_NONE;
            else if (strcmp(name, "vertical") == 0)
                g_gradient = GRADIENT_VERTICAL;
            else if (strcmp(name, "horizontal") == 0)
                g_gradient = GRADIENT_HORIZONTAL;
            else {
                fprintf(stderr, "Unknown gradient: %s\n", name);
                return 0;
            }
        } else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
            if (g_image_count >= MAX_IMAGES) {
                fprintf(stderr, "At most %d images may be loaded.\n", MAX_IMAGES);
                return 0;
            }
            if (!load_ppm(argv[++i], &g_images[g_image_count]))
                return 0;
            ++g_image_count;
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 0;
        }
    }
    return 1;
}

static void initialize_frequencies(void)
{
    const double low = 45.0;
    const double high = 16000.0;
    for (int i = 0; i < BAND_COUNT; ++i) {
        double position = (double)i / (BAND_COUNT - 1);
        g_frequencies[i] = (float)(low * pow(high / low, position));
    }
}

static void analyze_audio(void)
{
    float real[FFT_SIZE];
    float imaginary[FFT_SIZE] = { 0 };
    for (unsigned int i = 0; i < FFT_SIZE; ++i) {
        float window = 0.5f - 0.5f * cosf(
            6.2831853071795864769f * (float)i / (FFT_SIZE - 1));
        real[i] = g_samples[(g_sample_write + i) % FFT_SIZE] * window;
    }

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

    float magnitudes[FFT_SIZE / 2] = { 0 };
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

    float sample_rate = 48000.0f;
    float nyquist = sample_rate * 0.5f;
    float next_levels[BAND_COUNT];
    for (int band = 0; band < BAND_COUNT; ++band) {
        float center = g_frequencies[band];
        float low = fmaxf(20.0f, center * 0.70710678f);
        float high = fminf(nyquist, center * 1.41421356f);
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
        next_levels[band] = fminf(1.0f, peak * 4.0f);
    }

    g_dominant_frequency = strongest_bin * sample_rate / FFT_SIZE;
    for (int band = 0; band < BAND_COUNT; ++band)
        g_levels[band] = g_levels[band] * 0.68f + next_levels[band] * 0.32f;
}

static void set_foreground(Color color, Color *previous, int *valid)
{
    if (*valid && color.red == previous->red &&
        color.green == previous->green && color.blue == previous->blue)
        return;
    printf("\033[38;2;%u;%u;%um", color.red, color.green, color.blue);
    *previous = color;
    *valid = 1;
}

static void set_background(Color color, Color *previous, int *valid)
{
    if (*valid && color.red == previous->red &&
        color.green == previous->green && color.blue == previous->blue)
        return;
    printf("\033[48;2;%u;%u;%um", color.red, color.green, color.blue);
    *previous = color;
    *valid = 1;
}

static Color chart_color(float horizontal, float vertical)
{
    if (g_gradient == GRADIENT_NONE)
        return g_colors[0];
    return blend_colors(g_colors[0], g_colors[1],
                        g_gradient == GRADIENT_HORIZONTAL
                            ? horizontal : vertical);
}

static float band_level_at(float position)
{
    if (position <= 0.0f)
        return g_levels[0];
    if (position >= BAND_COUNT - 1)
        return g_levels[BAND_COUNT - 1];
    unsigned int lower = (unsigned int)position;
    float amount = position - lower;
    return g_levels[lower] * (1.0f - amount) +
           g_levels[lower + 1] * amount;
}

static unsigned int selected_image(void)
{
    if (g_image_count == 0)
        return 0;
    double ratio = log((double)g_dominant_frequency / 30.0) /
                   log(24000.0 / 30.0);
    if (ratio < 0.0)
        ratio = 0.0;
    if (ratio > 1.0)
        ratio = 1.0;
    unsigned int index = (unsigned int)(ratio * g_image_count);
    return index < g_image_count ? index : g_image_count - 1;
}

static void render_image_row(const Image *image, unsigned int row,
                             unsigned int rows, int columns)
{
    Color previous_foreground = { 0, 0, 0 };
    Color previous_background = { 0, 0, 0 };
    int foreground_valid = 0;
    int background_valid = 0;

    for (int column = 0; column < columns; ++column) {
        unsigned int source_x = (unsigned int)((uint64_t)column * image->width /
                                               (unsigned int)columns);
        unsigned int top_y = (unsigned int)((uint64_t)(row * 2) * image->height /
                                            (rows * 2));
        unsigned int bottom_y = (unsigned int)((uint64_t)(row * 2 + 1) *
                                               image->height /
                                               (rows * 2));
        if (top_y >= image->height)
            top_y = image->height - 1;
        if (bottom_y >= image->height)
            bottom_y = image->height - 1;
        const unsigned char *top = image->pixels +
            ((size_t)top_y * image->width + source_x) * 3;
        const unsigned char *bottom = image->pixels +
            ((size_t)bottom_y * image->width + source_x) * 3;
        Color top_color = { top[0], top[1], top[2] };
        Color bottom_color = { bottom[0], bottom[1], bottom[2] };
        set_foreground(top_color, &previous_foreground, &foreground_valid);
        set_background(bottom_color, &previous_background, &background_valid);
        printf("\342\226\200");
    }
    printf("\033[0m\033[K\n");
}

static void render_chart_row(int row, int rows, int columns)
{
    Color previous_foreground = { 0, 0, 0 };
    int foreground_valid = 0;
    int center_row = rows / 2;
    int center_column = columns / 2;

    for (int column = 0; column < columns; ++column) {
        float horizontal = columns > 1
            ? (float)column / (columns - 1) : 0.0f;
        float vertical = rows > 1
            ? 1.0f - (float)row / (rows - 1) : 0.0f;
        float level;
        int filled = 0;

        if (g_mode == MODE_HORIZONTAL) {
            float band_position = rows > 1
                ? (float)row * (BAND_COUNT - 1) / (rows - 1) : 0.0f;
            level = band_level_at(band_position);
            int extent = (int)(level * (columns / 2));
            filled = abs(column - center_column) <= extent;
        } else if (g_mode == MODE_LINE) {
            float band_position = columns > 1
                ? (float)column * (BAND_COUNT - 1) / (columns - 1) : 0.0f;
            level = band_level_at(band_position);
            int line_row = rows - 1 - (int)(level * (rows - 1) + 0.5f);
            filled = row == line_row;
        } else {
            unsigned int band = (unsigned int)((uint64_t)column * BAND_COUNT /
                                               (unsigned int)columns);
            if (band >= BAND_COUNT)
                band = BAND_COUNT - 1;
            level = g_levels[band];
            if (g_mode == MODE_MIRROR) {
                int extent = (int)(level * (rows / 2));
                filled = abs(row - center_row) <= extent;
            } else {
                int extent = (int)(level * rows);
                filled = row >= rows - extent;
            }
        }

        if (filled) {
            Color color = chart_color(horizontal, vertical);
            set_foreground(color, &previous_foreground, &foreground_valid);
            fputs(g_mode == MODE_LINE ? "*" : "\342\226\210", stdout);
        } else {
            printf(" ");
        }
    }
    printf("\033[0m\033[K\n");
}

static void format_frequency(float frequency, char *buffer, size_t capacity)
{
    if (frequency >= 1000.0f)
        snprintf(buffer, capacity, "%.1fk", frequency / 1000.0f);
    else
        snprintf(buffer, capacity, "%.0f", frequency);
}

static void render_terminal(void)
{
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 ||
        size.ws_col < 24 || size.ws_row < 12) {
        printf("\033[H\033[2JTerminal is too small (need at least 24x12).\n");
        fflush(stdout);
        return;
    }
    int columns = size.ws_col > MAX_TERMINAL_COLUMNS
        ? MAX_TERMINAL_COLUMNS : size.ws_col;
    int rows = size.ws_row > MAX_TERMINAL_ROWS
        ? MAX_TERMINAL_ROWS : size.ws_row;
    int chart_rows = rows - 7;
    if (chart_rows < 1)
        chart_rows = 1;

    printf("\033[H\033[0m\033[38;2;230;235;233mSPEANA LINUX");
    printf("\033[38;2;125;140;137m  |  %s  |  DOMINANT %.0f Hz",
           g_mode_names[g_mode], g_dominant_frequency);
    if (g_mode == MODE_IMAGES && g_image_count > 0) {
        printf("  |  IMAGE %u/%u", selected_image() + 1, g_image_count);
    }
    printf("\033[K\n");
    printf("\033[38;2;125;140;137m"
           "1 bars  2 mirror  3 horizontal mirror  4 line  5 images"
           "  [/] band  f frequency  c/C colors  g gradient  q quit"
           "\033[K\n");
    printf("\033[38;2;90;105;102mBAND CENTERS / Hz\033[K\n");
    for (int band = 0; band < BAND_COUNT; ++band) {
        int start = (int)((uint64_t)band * columns / BAND_COUNT);
        int end = (int)((uint64_t)(band + 1) * columns / BAND_COUNT);
        int cell_width = end - start;
        char frequency[16];
        format_frequency(g_frequencies[band], frequency, sizeof(frequency));
        int padding = cell_width - (int)strlen(frequency);
        if (padding < 0)
            padding = 0;
        Color label_color = (unsigned int)band == g_selected_band
            ? (Color){ 0, 230, 170 } : (Color){ 145, 158, 155 };
        printf("\033[38;2;%u;%u;%um", label_color.red,
               label_color.green, label_color.blue);
        for (int space = 0; space < padding / 2; ++space)
            putchar(' ');
        fputs(frequency, stdout);
        for (int space = 0; space < padding - padding / 2; ++space)
            putchar(' ');
    }
    printf("\033[0m\033[K\n");

    if (g_mode == MODE_IMAGES && g_image_count > 0) {
        const Image *image = &g_images[selected_image()];
        for (int row = 0; row < chart_rows; ++row) {
            render_image_row(image, (unsigned int)row, (unsigned int)chart_rows,
                             columns);
        }
    } else if (g_mode == MODE_IMAGES) {
        for (int row = 0; row < chart_rows; ++row) {
            if (row == chart_rows / 2) {
                printf("\033[38;2;125;140;137m"
                       "No PPM images loaded. Restart with --image FILE.ppm."
                       "\033[K\n");
            } else {
                printf("\033[K\n");
            }
        }
    } else {
        for (int row = 0; row < chart_rows; ++row)
            render_chart_row(row, chart_rows, columns);
    }

    printf("\033[38;2;80;94;91m"
           "Selected band %u: %.0f Hz  |  Gradient: %s"
           "  |  Source: PulseAudio / PipeWire monitor\033[K\n",
           g_selected_band, g_frequencies[g_selected_band],
           g_gradient_names[g_gradient]);
    printf("\033[0m\033[J");
    fflush(stdout);
}

static int prompt_input(const char *label, char *buffer, size_t capacity)
{
    printf("\033[0m\033[?25h\n%s", label);
    fflush(stdout);
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_original_terminal) != 0) {
        perror("tcsetattr");
        return 0;
    }
    if (!fgets(buffer, (int)capacity, stdin)) {
        struct termios raw = g_original_terminal;
        raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
        printf("\033[?25l");
        return 0;
    }
    struct termios raw = g_original_terminal;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        perror("tcsetattr");
        return 0;
    }
    printf("\033[?25l");
    buffer[strcspn(buffer, "\r\n")] = '\0';
    return 1;
}

static void handle_key(char key)
{
    if (key >= '1' && key <= '5') {
        g_mode = (VisualMode)(key - '1');
    } else if (key == '[') {
        g_selected_band = (g_selected_band + BAND_COUNT - 1) % BAND_COUNT;
    } else if (key == ']') {
        g_selected_band = (g_selected_band + 1) % BAND_COUNT;
    } else if (key == 'g') {
        g_gradient = (GradientMode)((g_gradient + 1) % 3);
    } else if (key == 'f') {
        char input[64];
        char prompt[96];
        snprintf(prompt, sizeof(prompt),
                 "Frequency for band %u (20-20000 Hz): ", g_selected_band);
        if (prompt_input(prompt, input, sizeof(input))) {
            char *end = NULL;
            double frequency = strtod(input, &end);
            if (end != input && *end == '\0' && isfinite(frequency) &&
                frequency >= 20.0 && frequency <= 20000.0)
                g_frequencies[g_selected_band] = (float)frequency;
        }
    } else if (key == 'c' || key == 'C') {
        char input[32];
        if (prompt_input(key == 'c' ? "Primary color (#RRGGBB): " :
                                      "Secondary color (#RRGGBB): ",
                         input, sizeof(input))) {
            Color color;
            if (parse_color(input, &color))
                g_colors[key == 'c' ? 0 : 1] = color;
        }
    } else if (key == 'q' || key == 'Q') {
        g_interrupted = 1;
    }
}

static void handle_keyboard(void)
{
    char keys[32];
    ssize_t count = read(STDIN_FILENO, keys, sizeof(keys));
    if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        perror("read");
        g_interrupted = 1;
        return;
    }
    for (ssize_t i = 0; i < count; ++i)
        handle_key(keys[i]);
}

int main(int argc, char **argv)
{
    initialize_frequencies();
    const char *source = getenv("PULSE_SOURCE");
    if (!source || !*source)
        source = "@DEFAULT_MONITOR@";
    int options_result = parse_options(argc, argv, &source);
    if (options_result == 2) {
        release_images();
        return 0;
    }
    if (!options_result) {
        release_images();
        return 2;
    }

    pa_sample_spec specification = {
        .format = PA_SAMPLE_FLOAT32NE,
        .rate = 48000,
        .channels = 2
    };
    int pulse_error = 0;
    pa_simple *audio = pa_simple_new(
        NULL, "Speana Linux", PA_STREAM_RECORD, source,
        "Desktop audio spectrum", &specification, NULL, NULL, &pulse_error);
    if (!audio) {
        fprintf(stderr, "Cannot open PulseAudio/PipeWire source '%s': %s\n",
                source, pa_strerror(pulse_error));
        release_images();
        return 1;
    }

    if (!enable_terminal()) {
        pa_simple_free(audio);
        release_images();
        return 1;
    }

    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    uint64_t last_analysis = monotonic_milliseconds();
    uint64_t last_render = last_analysis;
    float input[READ_FRAMES * 2];
    while (!g_interrupted) {
        if (pa_simple_read(audio, input, sizeof(input), &pulse_error) < 0) {
            if (g_interrupted && pulse_error == EINTR)
                break;
            fprintf(stderr, "\nAudio capture failed: %s\n",
                    pa_strerror(pulse_error));
            break;
        }

        for (unsigned int frame = 0; frame < READ_FRAMES; ++frame) {
            float sample = (input[frame * 2] + input[frame * 2 + 1]) * 0.5f;
            if (!isfinite(sample))
                sample = 0.0f;
            g_samples[g_sample_write] = sample;
            g_sample_write = (g_sample_write + 1) % FFT_SIZE;
            if (g_sample_count < FFT_SIZE)
                ++g_sample_count;
        }

        handle_keyboard();
        uint64_t now = monotonic_milliseconds();
        if (g_sample_count == FFT_SIZE && now - last_analysis >= 30) {
            analyze_audio();
            last_analysis = now;
        }
        if (now - last_render >= 50) {
            render_terminal();
            last_render = now;
        }
    }

    restore_terminal();
    pa_simple_free(audio);
    release_images();
    return 0;
}
