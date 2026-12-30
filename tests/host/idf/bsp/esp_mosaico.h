// SPDX-License-Identifier: Apache-2.0
/* Host stand-in for the BSP header app_i2c.c includes. The values mirror
 * submodule/esp-mosaico-bsp/components/esp-mosaico-bsp/include/bsp/esp_mosaico.h
 * (BSP_SUBBOARD_I2C_PORT_V1_2 = I2C_NUM_1, SDA = GPIO_NUM_0, SCL = GPIO_NUM_1);
 * the fake driver in test_i2c.c checks what the component passes. */
#pragma once

#define BSP_SUBBOARD_I2C_PORT_V1_2 1 /* I2C_NUM_1. */
#define BSP_SUBBOARD_I2C_SDA       0 /* GPIO_NUM_0. */
#define BSP_SUBBOARD_I2C_SCL       1 /* GPIO_NUM_1. */
