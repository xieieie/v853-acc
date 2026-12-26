#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "gpioX.h"
#include <linux/gpio.h>

static int g_chip_fd = -1;
#define GPIO_CHIP "/dev/gpiochip0"

int gpio_chip_open(void)
{
    if (g_chip_fd >= 0)
        return 0;

    g_chip_fd = open(GPIO_CHIP, O_RDWR);
    if (g_chip_fd < 0) {
        perror("open gpiochip failed");
        return -1;
    }
    return 0;
}

gpio_handle_t *gpio_request(gpio_port port, unsigned int offset, gpio_dir_t dir)
{
    struct gpiohandle_request req = {0};
    gpio_handle_t *gh;

    if (g_chip_fd < 0)
        return NULL;

    gh = calloc(1, sizeof(gpio_handle_t));
    if (!gh)
        return NULL;

    gh->offset = port+offset;
    gh->dir = dir;

    req.lineoffsets[0] = port+offset;
    req.lines = 1;

    if (dir == GPIO_DIR_OUT) {
        req.flags = GPIOHANDLE_REQUEST_OUTPUT;
        req.default_values[0] = 0;
    } else {
        req.flags = GPIOHANDLE_REQUEST_INPUT;
    }

    snprintf(req.consumer_label, sizeof(req.consumer_label),
             "gpio_industrial");

    if (ioctl(g_chip_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0) {
        perror("GPIO_GET_LINEHANDLE_IOCTL failed");
        free(gh);
        return NULL;
    }

    gh->line_fd = req.fd;
    return gh;
}

int gpio_read(gpio_handle_t *gh)
{
    struct gpiohandle_data data = {0};

    if (!gh || gh->line_fd < 0)
        return -1;

    if (ioctl(gh->line_fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &data) < 0) {
        perror("GPIOHANDLE_GET_LINE_VALUES_IOCTL failed");
        return -1;
    }

    return data.values[0];
}

int gpio_write(gpio_handle_t *gh, int value)
{
    struct gpiohandle_data data = {0};

    if (!gh || gh->line_fd < 0 || gh->dir != GPIO_DIR_OUT)
        return -1;

    data.values[0] = !!value;

    if (ioctl(gh->line_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &data) < 0) {
        perror("GPIOHANDLE_SET_LINE_VALUES_IOCTL failed");
        return -1;
    }

    return 0;
}

void gpio_release(gpio_handle_t *gh)
{
    if (!gh)
        return;

    if (gh->line_fd >= 0)
        close(gh->line_fd);

    free(gh);
}

void gpio_chip_close(void)
{
    if (g_chip_fd >= 0) {
        close(g_chip_fd);
        g_chip_fd = -1;
    }
}