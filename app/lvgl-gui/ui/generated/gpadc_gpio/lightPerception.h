#ifndef LIGHTPERCEPTION_H__
#define LIGHTPERCEPTION_H__

int createLightPerceptionThread(void);
void destoryLightPerceptionThread(void);
int getGpadcVol(void);
int restoreLightPerception(void);

/**
 * @brief 一次性读取 GPADC3 的电压值（mV），用于区分硬件版本
 * @param mv 输出参数，读到有效电压时写入
 * @return 0 读到电压，-1 未读到/读取失败
 */
int getGpadc3Vol(int *mv);
#endif
