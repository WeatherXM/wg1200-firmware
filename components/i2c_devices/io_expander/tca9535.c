/**
 * @file tca9535.c
 * @brief TCA9535 driver header.
 * @version 0.1
 * @date 2022-12-01
 *
 * @copyright Copyright 2022 Seeed Technology Co. Ltd.
 *
 *      Licensed under the Apache License, Version 2.0 (the "License");
 *      you may not use this file except in compliance with the License.
 *      You may obtain a copy of the License at
 *
 *               http://www.apache.org/licenses/LICENSE-2.0
 *
 *      Unless required by applicable law or agreed to in writing, software
 *      distributed under the License is distributed on an "AS IS" BASIS,
 *      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *      See the License for the specific language governing permissions and
 *      limitations under the License.
 */

#include "esp_log.h"
#include "bsp_i2c.h"
#include "esp_check.h"
#include "bsp_board.h"
#include "tca9535.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "tca9535";

#define tca9535_INPUT_PORT_REG          (0x00)
#define tca9535_OUTPUT_PORT_REG         (0x02)
#define tca9535_POLARITY_INVERSION_REG  (0x04)
#define tca9535_CONFIGURATION_REG       (0x06)

static i2c_bus_device_handle_t tca9535_handle = NULL;
static i2c_cmd_handle_t g_i2c_cmd;
static uint16_t output_reg = 0;
static uint16_t configuration_reg = 0;
static SemaphoreHandle_t g_tca9535_lock = NULL;

static esp_err_t tca9535_read_16(uint8_t reg_addr, uint16_t *data)
{
    return i2c_bus_read_bytes(tca9535_handle, reg_addr, 2, (uint8_t *)data);
}

static esp_err_t tca9535_write_16(uint8_t reg_addr, uint16_t data)
{
    return i2c_bus_write_bytes(tca9535_handle, reg_addr, 2, (uint8_t *)(&data));
}

esp_err_t tca9535_init(uint8_t i2c_addr)
{
    esp_err_t ret = ESP_OK;
    ESP_RETURN_ON_FALSE(NULL == tca9535_handle, ESP_FAIL, TAG, "tca9535 already initialized");

    if (g_tca9535_lock == NULL) {
        g_tca9535_lock = xSemaphoreCreateRecursiveMutex();
    }

    bsp_i2c_add_device(&tca9535_handle, i2c_addr);
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_FAIL, TAG, "add i2c bus device failed");

    return ESP_OK;

    //output_reg = 0;
    //configuration_reg = 0xffff;
    //ret = tca9535_write_16(tca9535_OUTPUT_PORT_REG, output_reg);
    //ret |= tca9535_write_16(tca9535_CONFIGURATION_REG, configuration_reg);
    //return ESP_OK == ret ? ESP_OK : ESP_FAIL;
}

esp_err_t tca9535_set_direction(uint8_t pin, bool is_output)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_FAIL, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(pin < 16, ESP_FAIL, TAG, "pin is invailed");
    if (g_tca9535_lock) xSemaphoreTakeRecursive(g_tca9535_lock, portMAX_DELAY);
    if (is_output) {
        configuration_reg &= ~BIT(pin);
    } else {
        configuration_reg |= BIT(pin);
    }
    esp_err_t err = tca9535_write_16(tca9535_CONFIGURATION_REG, configuration_reg);
    if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    return err;
}

esp_err_t tca9535_set_level(uint8_t pin, bool level)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_FAIL, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(pin < 16, ESP_FAIL, TAG, "pin is invailed");
    if (g_tca9535_lock) xSemaphoreTakeRecursive(g_tca9535_lock, portMAX_DELAY);
    if (level) {
        output_reg |= BIT(pin);
    } else {
        output_reg &= ~BIT(pin);
    }
    esp_err_t err = tca9535_write_16(tca9535_OUTPUT_PORT_REG, output_reg);
    if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    return err;
}

esp_err_t tca9535_read_output_pins(uint16_t *pin_val)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_FAIL, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(NULL != pin_val, ESP_ERR_INVALID_ARG, TAG, "pin_val is NULL");
    if (g_tca9535_lock) xSemaphoreTakeRecursive(g_tca9535_lock, portMAX_DELAY);
    esp_err_t ret = tca9535_read_16(tca9535_OUTPUT_PORT_REG, &output_reg);
    *pin_val = output_reg;
    if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    return ret;
}

esp_err_t tca9535_read_input_pins(uint16_t *pin_val)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_FAIL, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(NULL != pin_val, ESP_ERR_INVALID_ARG, TAG, "pin_val is NULL");
    if (g_tca9535_lock) xSemaphoreTakeRecursive(g_tca9535_lock, portMAX_DELAY);
    esp_err_t ret = tca9535_read_16(tca9535_INPUT_PORT_REG, pin_val);
    if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    return ret;
}


esp_err_t tca9535_multi_write_start(void)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_ERR_INVALID_STATE, TAG, "tca9535 is not initialized");
    if (g_tca9535_lock) xSemaphoreTakeRecursive(g_tca9535_lock, portMAX_DELAY);
    if (NULL != g_i2c_cmd) {
        if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
        ESP_LOGE(TAG, "tca9535_multi_write_end is not be called");
        return ESP_ERR_INVALID_STATE;
    }
    g_i2c_cmd = i2c_cmd_link_create();
    if (g_i2c_cmd == NULL) {
        if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
        return ESP_ERR_NO_MEM;
    }
    uint8_t addr = i2c_bus_device_get_address(tca9535_handle);

    i2c_master_start(g_i2c_cmd);
    i2c_master_write_byte(g_i2c_cmd, (addr << 1) | I2C_MASTER_WRITE, I2C_ACK_CHECK_EN);
    esp_err_t err = i2c_master_write_byte(g_i2c_cmd, tca9535_OUTPUT_PORT_REG, I2C_ACK_CHECK_EN);
    if (err != ESP_OK) {
        i2c_cmd_link_delete(g_i2c_cmd);
        g_i2c_cmd = NULL;
        if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    }
    return err;
}

esp_err_t tca9535_multi_write_new_level(int pin, bool new_level)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_ERR_INVALID_STATE, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(NULL != g_i2c_cmd, ESP_ERR_INVALID_STATE, TAG, "tca9535_multi_write_start is not be called");
    if (new_level) {
        output_reg |= BIT(pin);
    } else {
        output_reg &= ~BIT(pin);
    }
    return i2c_master_write(g_i2c_cmd, (uint8_t *)(&output_reg), 2, I2C_ACK_CHECK_EN);
}

esp_err_t tca9535_multi_write_end(void)
{
    ESP_RETURN_ON_FALSE(NULL != tca9535_handle, ESP_ERR_INVALID_STATE, TAG, "tca9535 is not initialized");
    ESP_RETURN_ON_FALSE(NULL != g_i2c_cmd, ESP_ERR_INVALID_STATE, TAG, "tca9535_multi_write_start is not be called");
    i2c_master_stop(g_i2c_cmd);
    esp_err_t ret_val = i2c_bus_cmd_begin(tca9535_handle, g_i2c_cmd);
    i2c_cmd_link_delete(g_i2c_cmd);
    g_i2c_cmd = NULL;
    if (g_tca9535_lock) xSemaphoreGiveRecursive(g_tca9535_lock);
    return ret_val;
}
