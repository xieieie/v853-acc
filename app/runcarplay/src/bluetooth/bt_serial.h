#ifndef BT_SERIAL_H
#define BT_SERIAL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BT_LOG(fmt, ...) \
    printf("[BT_LOG] " fmt, ##__VA_ARGS__)

typedef enum{
    BT_INIT,
    BT_STANDBY,
    BT_CONNECTING,
    BT_CONNECTED,
    BT_CALL_OUT,
    BT_CALL_IN,
    BT_CALLING,
}PHONE_STA;

typedef void (*bt_data_callback)(const char *line, void *user_arg);

int bt_serial_init(const char *dev, int baudrate, bt_data_callback cb, void *user_arg);

int bt_serial_send(const char *cmd);

int bt_serial_send_raw(const char *data, int len);

void bt_serial_cleanup(void);

int get_BT_connect_state(void);

int bt_serial_get_phone_addr(char *buf, int buf_len);

int get_BT_call_state(void);

int get_BT_connected_name(char *buf, int buf_len);

void on_bt_data(const char *line, void *arg);

void clear_BT_pair_info(void);

void BT_phone_answer(void);

void BT_phone_hangup(void);

void get_bt_dev_name(char *str, int n);
#ifdef __cplusplus
}
#endif

#endif // BT_SERIAL_H