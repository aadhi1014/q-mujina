/*
 * Avalon Q SPI OLED, reconstructed from the supplied stock mm_miner dumps.
 * GPIO 23 = D/C, GPIO 24 = active-low RES; SPI 1.0 mode 0, 10 MHz.
 * Stock configures 128x32 (A8 1F), with four pages, NOT 128x64.
 *
 * Build (Linux cross toolchain; does not use the repository build):
 * riscv64-linux-gnu-gcc -static -O2 -std=c11 -Wall -Wextra -Werror \
 *   -march=rv64gc -mabi=lp64d -o mujina_oled mujina_oled.c
 * Usage: ./mujina_oled "MUJINA" "160/160" "92 TH/s" "ip 10.0.0.42"
 * Up to four lines, 21 glyphs each; zero arguments clears the display.
 * ASCII space through z is supported. Other bytes render as '?'.
 * The GPIO exports and the displayed image persist after exit.
 * Offline reverse engineering only: this implementation has not been HW-tested.
 */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <linux/spi/spidev.h>

enum { GPIO_DC = 23, GPIO_RES = 24, WIDTH = 128, PAGES = 4, GLYPH_WIDTH = 6 };
static const uint32_t requested_speed = 10000000U;
static int spi_fd = -1;
static int dc_fd = -1;
static int res_fd = -1;
static uint32_t spi_speed;

/* Exact .data[0x99390..0x995b7], asc2_0806; see 0x30d4a..0x30d62.
 * Rows 0..90 = ASCII 32..122. Row 91 is stock's six-byte 0x14 filler,
 * not a usable '{' glyph. Keep it for byte-exact extraction provenance.
 * Each byte is a vertical column, bit 0 at the low bit of the SSD1306 page.
 */
static const uint8_t font6x8[92][6] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, /* 32 ' ' */
    { 0x00, 0x00, 0x00, 0x2f, 0x00, 0x00 }, /* 33 '!' */
    { 0x00, 0x00, 0x07, 0x00, 0x07, 0x00 }, /* 34 '"' */
    { 0x00, 0x14, 0x7f, 0x14, 0x7f, 0x14 }, /* 35 '#' */
    { 0x00, 0x24, 0x2a, 0x7f, 0x2a, 0x12 }, /* 36 '$' */
    { 0x00, 0x62, 0x64, 0x08, 0x13, 0x23 }, /* 37 '%' */
    { 0x00, 0x36, 0x49, 0x55, 0x22, 0x50 }, /* 38 '&' */
    { 0x00, 0x00, 0x05, 0x03, 0x00, 0x00 }, /* 39 "'" */
    { 0x00, 0x00, 0x1c, 0x22, 0x41, 0x00 }, /* 40 '(' */
    { 0x00, 0x00, 0x41, 0x22, 0x1c, 0x00 }, /* 41 ')' */
    { 0x00, 0x14, 0x08, 0x3e, 0x08, 0x14 }, /* 42 '*' */
    { 0x00, 0x08, 0x08, 0x3e, 0x08, 0x08 }, /* 43 '+' */
    { 0x00, 0x00, 0x00, 0xa0, 0x60, 0x00 }, /* 44 ',' */
    { 0x00, 0x08, 0x08, 0x08, 0x08, 0x08 }, /* 45 '-' */
    { 0x00, 0x00, 0x60, 0x60, 0x00, 0x00 }, /* 46 '.' */
    { 0x00, 0x20, 0x10, 0x08, 0x04, 0x02 }, /* 47 '/' */
    { 0x00, 0x3e, 0x51, 0x49, 0x45, 0x3e }, /* 48 '0' */
    { 0x00, 0x00, 0x42, 0x7f, 0x40, 0x00 }, /* 49 '1' */
    { 0x00, 0x42, 0x61, 0x51, 0x49, 0x46 }, /* 50 '2' */
    { 0x00, 0x21, 0x41, 0x45, 0x4b, 0x31 }, /* 51 '3' */
    { 0x00, 0x18, 0x14, 0x12, 0x7f, 0x10 }, /* 52 '4' */
    { 0x00, 0x27, 0x45, 0x45, 0x45, 0x39 }, /* 53 '5' */
    { 0x00, 0x3c, 0x4a, 0x49, 0x49, 0x30 }, /* 54 '6' */
    { 0x00, 0x01, 0x71, 0x09, 0x05, 0x03 }, /* 55 '7' */
    { 0x00, 0x36, 0x49, 0x49, 0x49, 0x36 }, /* 56 '8' */
    { 0x00, 0x06, 0x49, 0x49, 0x29, 0x1e }, /* 57 '9' */
    { 0x00, 0x00, 0x36, 0x36, 0x00, 0x00 }, /* 58 ':' */
    { 0x00, 0x00, 0x56, 0x36, 0x00, 0x00 }, /* 59 ';' */
    { 0x00, 0x08, 0x14, 0x22, 0x41, 0x00 }, /* 60 '<' */
    { 0x00, 0x14, 0x14, 0x14, 0x14, 0x14 }, /* 61 '=' */
    { 0x00, 0x00, 0x41, 0x22, 0x14, 0x08 }, /* 62 '>' */
    { 0x00, 0x02, 0x01, 0x51, 0x09, 0x06 }, /* 63 '?' */
    { 0x00, 0x32, 0x49, 0x59, 0x51, 0x3e }, /* 64 '@' */
    { 0x00, 0x7c, 0x12, 0x11, 0x12, 0x7c }, /* 65 'A' */
    { 0x00, 0x7f, 0x49, 0x49, 0x49, 0x36 }, /* 66 'B' */
    { 0x00, 0x3e, 0x41, 0x41, 0x41, 0x22 }, /* 67 'C' */
    { 0x00, 0x7f, 0x41, 0x41, 0x22, 0x1c }, /* 68 'D' */
    { 0x00, 0x7f, 0x49, 0x49, 0x49, 0x41 }, /* 69 'E' */
    { 0x00, 0x7f, 0x09, 0x09, 0x09, 0x01 }, /* 70 'F' */
    { 0x00, 0x3e, 0x41, 0x49, 0x49, 0x7a }, /* 71 'G' */
    { 0x00, 0x7f, 0x08, 0x08, 0x08, 0x7f }, /* 72 'H' */
    { 0x00, 0x00, 0x41, 0x7f, 0x41, 0x00 }, /* 73 'I' */
    { 0x00, 0x20, 0x40, 0x41, 0x3f, 0x01 }, /* 74 'J' */
    { 0x00, 0x7f, 0x08, 0x14, 0x22, 0x41 }, /* 75 'K' */
    { 0x00, 0x7f, 0x40, 0x40, 0x40, 0x40 }, /* 76 'L' */
    { 0x00, 0x7f, 0x02, 0x0c, 0x02, 0x7f }, /* 77 'M' */
    { 0x00, 0x7f, 0x04, 0x08, 0x10, 0x7f }, /* 78 'N' */
    { 0x00, 0x3e, 0x41, 0x41, 0x41, 0x3e }, /* 79 'O' */
    { 0x00, 0x7f, 0x09, 0x09, 0x09, 0x06 }, /* 80 'P' */
    { 0x00, 0x3e, 0x41, 0x51, 0x21, 0x5e }, /* 81 'Q' */
    { 0x00, 0x7f, 0x09, 0x19, 0x29, 0x46 }, /* 82 'R' */
    { 0x00, 0x46, 0x49, 0x49, 0x49, 0x31 }, /* 83 'S' */
    { 0x00, 0x01, 0x01, 0x7f, 0x01, 0x01 }, /* 84 'T' */
    { 0x00, 0x3f, 0x40, 0x40, 0x40, 0x3f }, /* 85 'U' */
    { 0x00, 0x1f, 0x20, 0x40, 0x20, 0x1f }, /* 86 'V' */
    { 0x00, 0x3f, 0x40, 0x38, 0x40, 0x3f }, /* 87 'W' */
    { 0x00, 0x63, 0x14, 0x08, 0x14, 0x63 }, /* 88 'X' */
    { 0x00, 0x07, 0x08, 0x70, 0x08, 0x07 }, /* 89 'Y' */
    { 0x00, 0x61, 0x51, 0x49, 0x45, 0x43 }, /* 90 'Z' */
    { 0x00, 0x00, 0x7f, 0x41, 0x41, 0x00 }, /* 91 '[' */
    { 0x00, 0x55, 0x2a, 0x55, 0x2a, 0x55 }, /* 92 '\\' */
    { 0x00, 0x00, 0x41, 0x41, 0x7f, 0x00 }, /* 93 ']' */
    { 0x00, 0x04, 0x02, 0x01, 0x02, 0x04 }, /* 94 '^' */
    { 0x00, 0x40, 0x40, 0x40, 0x40, 0x40 }, /* 95 '_' */
    { 0x00, 0x00, 0x01, 0x02, 0x04, 0x00 }, /* 96 '`' */
    { 0x00, 0x20, 0x54, 0x54, 0x54, 0x78 }, /* 97 'a' */
    { 0x00, 0x7f, 0x48, 0x44, 0x44, 0x38 }, /* 98 'b' */
    { 0x00, 0x38, 0x44, 0x44, 0x44, 0x20 }, /* 99 'c' */
    { 0x00, 0x38, 0x44, 0x44, 0x48, 0x7f }, /* 100 'd' */
    { 0x00, 0x38, 0x54, 0x54, 0x54, 0x18 }, /* 101 'e' */
    { 0x00, 0x08, 0x7e, 0x09, 0x01, 0x02 }, /* 102 'f' */
    { 0x00, 0x18, 0xa4, 0xa4, 0xa4, 0x7c }, /* 103 'g' */
    { 0x00, 0x7f, 0x08, 0x04, 0x04, 0x78 }, /* 104 'h' */
    { 0x00, 0x00, 0x44, 0x7d, 0x40, 0x00 }, /* 105 'i' */
    { 0x00, 0x40, 0x80, 0x84, 0x7d, 0x00 }, /* 106 'j' */
    { 0x00, 0x7f, 0x10, 0x28, 0x44, 0x00 }, /* 107 'k' */
    { 0x00, 0x00, 0x41, 0x7f, 0x40, 0x00 }, /* 108 'l' */
    { 0x00, 0x7c, 0x04, 0x18, 0x04, 0x78 }, /* 109 'm' */
    { 0x00, 0x7c, 0x08, 0x04, 0x04, 0x78 }, /* 110 'n' */
    { 0x00, 0x38, 0x44, 0x44, 0x44, 0x38 }, /* 111 'o' */
    { 0x00, 0xfc, 0x24, 0x24, 0x24, 0x18 }, /* 112 'p' */
    { 0x00, 0x18, 0x24, 0x24, 0x18, 0xfc }, /* 113 'q' */
    { 0x00, 0x7c, 0x08, 0x04, 0x04, 0x08 }, /* 114 'r' */
    { 0x00, 0x48, 0x54, 0x54, 0x54, 0x20 }, /* 115 's' */
    { 0x00, 0x04, 0x3f, 0x44, 0x40, 0x20 }, /* 116 't' */
    { 0x00, 0x3c, 0x40, 0x40, 0x20, 0x7c }, /* 117 'u' */
    { 0x00, 0x1c, 0x20, 0x40, 0x20, 0x1c }, /* 118 'v' */
    { 0x00, 0x3c, 0x40, 0x30, 0x40, 0x3c }, /* 119 'w' */
    { 0x00, 0x44, 0x28, 0x10, 0x28, 0x44 }, /* 120 'x' */
    { 0x00, 0x1c, 0xa0, 0xa0, 0xa0, 0x7c }, /* 121 'y' */
    { 0x00, 0x44, 0x64, 0x54, 0x4c, 0x44 }, /* 122 'z' */
    { 0x14, 0x14, 0x14, 0x14, 0x14, 0x14 }, /* 123 stock filler (not a brace) */
};

/* All 24 direct OLED_WR_Byte calls before OLED_Clear, 0x31246..0x3131c.
 * The 25th direct call is AF, issued AFTER clear (0x3132a).
 */
static const uint8_t init_commands[] = {
    0xae, 0x00, 0x10, 0x00, 0xb0, 0x81, 0xff, 0xa1,
    0xa6, 0xa8, 0x1f, 0xc8, 0xd3, 0x00, 0xd5, 0x80,
    0xd9, 0x1f, 0xda, 0x00, 0xdb, 0x40, 0x8d, 0x14
};

static int sleep_ms(unsigned int ms)
{
    struct timespec delay = { (time_t)(ms / 1000U), (long)(ms % 1000U) * 1000000L };
    while (nanosleep(&delay, &delay) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return 0;
}

/* Sysfs attributes are single writes; a partial write is an error. */
static int attribute_write(int fd, const void *data, size_t length)
{
    ssize_t written;
    do {
        written = write(fd, data, length);
    } while (written < 0 && errno == EINTR);
    if (written < 0)
        return -1;
    if ((size_t)written != length) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int path_write(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int result = attribute_write(fd, value, strlen(value));
    int saved_errno = errno;
    if (close(fd) < 0 && result == 0)
        return -1;
    errno = saved_errno;
    return result;
}

static int gpio_output(unsigned int gpio)
{
    char number[16];
    char path[96];
    (void)snprintf(number, sizeof(number), "%u", gpio);
    if (path_write("/sys/class/gpio/export", number) < 0 && errno != EBUSY)
        return -1;

    /* Exported attributes may appear asynchronously. GPIO levels below are
     * physical levels; normalize active_low before setting the direction.
     */
    (void)snprintf(path, sizeof(path), "/sys/class/gpio/gpio%u/active_low", gpio);
    for (unsigned int attempt = 0; ; ++attempt) {
        if (path_write(path, "0") == 0)
            break;
        if (errno != ENOENT || attempt == 100U)
            return -1;
        if (sleep_ms(1) < 0)
            return -1;
    }
    (void)snprintf(path, sizeof(path), "/sys/class/gpio/gpio%u/direction", gpio);
    if (path_write(path, "low") < 0)
        return -1;
    (void)snprintf(path, sizeof(path), "/sys/class/gpio/gpio%u/value", gpio);
    return open(path, O_WRONLY | O_CLOEXEC);
}

static int gpio_level(int fd, int high)
{
    if (lseek(fd, 0, SEEK_SET) < 0)
        return -1;
    return attribute_write(fd, high ? "1" : "0", 1);
}

static int spi_ioctl(unsigned long request, void *arg)
{
    int result;
    do {
        result = ioctl(spi_fd, request, arg);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int spi_configure(void)
{
    uint8_t mode = SPI_MODE_0;
    uint8_t bits = 8;
    spi_speed = requested_speed;
    if (spi_ioctl(SPI_IOC_WR_MODE, &mode) < 0 ||
        spi_ioctl(SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        spi_ioctl(SPI_IOC_WR_MAX_SPEED_HZ, &spi_speed) < 0 ||
        spi_ioctl(SPI_IOC_RD_MODE, &mode) < 0 ||
        spi_ioctl(SPI_IOC_RD_BITS_PER_WORD, &bits) < 0 ||
        spi_ioctl(SPI_IOC_RD_MAX_SPEED_HZ, &spi_speed) < 0)
        return -1;
    if (mode != SPI_MODE_0 || bits != 8 || spi_speed == 0 || spi_speed > requested_speed) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

static int oled_write(const uint8_t *data, size_t count, int is_data)
{
    if (gpio_level(dc_fd, is_data) < 0)
        return -1;
    struct spi_ioc_transfer transfer;
    memset(&transfer, 0, sizeof(transfer));
    transfer.tx_buf = (uint64_t)(uintptr_t)data;
    transfer.len = (uint32_t)count;
    transfer.speed_hz = spi_speed;
    transfer.bits_per_word = 8;
    int result = spi_ioctl(SPI_IOC_MESSAGE(1), &transfer);
    if (result < 0)
        return -1;
    if ((size_t)result != count) {
        errno = EIO;
        return -1;
    }
    return 0;
}

static int command(uint8_t value)
{
    return oled_write(&value, 1, 0);
}

/* OLED_Set_Pos (0x30b18): page command, high column nibble, low nibble. */
static int set_pos(unsigned int column, unsigned int page)
{
    if (column >= WIDTH || page >= PAGES) {
        errno = EINVAL;
        return -1;
    }
    if (command((uint8_t)(0xb0U + page)) < 0 ||
        command((uint8_t)(0x10U | (column >> 4))) < 0 ||
        command((uint8_t)(column & 0x0fU)) < 0)
        return -1;
    return 0;
}

static int clear_screen(void)
{
    static const uint8_t blank[WIDTH] = { 0 };
    for (unsigned int page = 0; page < PAGES; ++page) {
        /* Match OLED_Clear's low-then-high column command order. */
        if (command((uint8_t)(0xb0U + page)) < 0 ||
            command(0x00) < 0 || command(0x10) < 0 ||
            oled_write(blank, sizeof(blank), 1) < 0)
            return -1;
    }
    return 0;
}

static int initialize_display(void)
{
    if (gpio_level(res_fd, 0) < 0 || sleep_ms(200) < 0 || gpio_level(res_fd, 1) < 0)
        return -1;
    /* Stock starts commands immediately after RES_Set. Allow an extra 1 ms
     * settling time here; the verified low reset pulse remains 200 ms.
     */
    if (sleep_ms(1) < 0)
        return -1;
    for (size_t i = 0; i < sizeof(init_commands); ++i) {
        if (command(init_commands[i]) < 0)
            return -1;
    }
    if (clear_screen() < 0 || command(0xaf) < 0)
        return -1;
    /* oled_init wrapper at 0x305fe..0x3060a: ColorTurn(0), DisplayTurn(1).
     * These final A6 C0 A0 commands establish the stock visible orientation.
     */
    if (command(0xa6) < 0 || command(0xc0) < 0 || command(0xa0) < 0)
        return -1;
    return 0;
}

static int draw_line(unsigned int page, const char *text)
{
    uint8_t pixels[WIDTH] = { 0 };
    for (unsigned int cell = 0; cell < WIDTH / GLYPH_WIDTH && text[cell] != '\0'; ++cell) {
        unsigned char character = (unsigned char)text[cell];
        if (character < 32 || character > 122)
            character = '?';
        memcpy(pixels + cell * GLYPH_WIDTH, font6x8[character - 32], GLYPH_WIDTH);
    }
    if (set_pos(0, page) < 0)
        return -1;
    return oled_write(pixels, sizeof(pixels), 1);
}

static void release_fds(void)
{
    if (res_fd >= 0)
        (void)close(res_fd);
    if (dc_fd >= 0)
        (void)close(dc_fd);
    if (spi_fd >= 0)
        (void)close(spi_fd);
    res_fd = dc_fd = spi_fd = -1;
}

int main(int argc, char **argv)
{
    int first_line = 1;
    const char *operation = "open /dev/spidev1.0";
    if (argc > 1 && strcmp(argv[1], "--help") == 0) {
        puts("Usage: mujina_oled [--] [line1 [line2 [line3 [line4]]]]\n"
             "Four 21-character lines on the stock 128x32 OLED; no lines clears it.\n"
             "ASCII space..z; unsupported bytes become '?'; long lines are clipped.");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--") == 0)
        first_line = 2;
    if (argc - first_line > PAGES) {
        fputs("mujina_oled: at most four text lines (see --help)\n", stderr);
        return 2;
    }
    spi_fd = open("/dev/spidev1.0", O_RDWR | O_CLOEXEC);
    if (spi_fd < 0)
        goto fail;
    operation = "configure SPI mode 0, 8 bits, 10 MHz";
    if (spi_configure() < 0)
        goto fail;
    operation = "configure GPIO 23 (D/C)";
    dc_fd = gpio_output(GPIO_DC);
    if (dc_fd < 0)
        goto fail;
    operation = "configure GPIO 24 (RES)";
    res_fd = gpio_output(GPIO_RES);
    if (res_fd < 0)
        goto fail;
    operation = "reset/initialize/clear OLED";
    if (initialize_display() < 0)
        goto fail;
    operation = "render OLED text";
    for (int arg = first_line; arg < argc; ++arg) {
        if (draw_line((unsigned int)(arg - first_line), argv[arg]) < 0)
            goto fail;
    }
    release_fds();
    return 0;
fail:
    {
        int saved_errno = errno;
        fprintf(stderr, "mujina_oled: %s: %s\n", operation, strerror(saved_errno));
        release_fds();
        return 1;
    }
}
