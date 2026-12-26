#ifndef GPIOX_H__
#define GPIOX_H__

typedef enum{
    PA = 0,
    PB = 0+32*1,
    PC = 0+32*2,
    PD = 0+32*3,
    PE = 0+32*4,
    PF = 0+32*5,
    PG = 0+32*6,
    PH = 0+32*7,
    PI = 0+32*8,
}gpio_port;

typedef enum {
    GPIO_DIR_IN  = 0,
    GPIO_DIR_OUT = 1,
} gpio_dir_t;

typedef struct {
    int chip_fd;      // gpiochip 文件描述符
    int line_fd;      // GPIO 句柄 fd
    unsigned int offset;
    gpio_dir_t dir;
} gpio_handle_t;

int gpio_chip_open(void);
gpio_handle_t *gpio_request(gpio_port port, unsigned int offset, gpio_dir_t dir);
int gpio_read(gpio_handle_t *gh);
int gpio_write(gpio_handle_t *gh, int value);
void gpio_release(gpio_handle_t *gh);
void gpio_chip_close(void);
#endif