/*
 * MMS3 master for the fan HAT (CH32V003 as I2C slave, see
 * dts/bindings/konar,ch32v003_as_i2c_slave.yaml for the register map).
 *
 * Runs the same routine the CH32V003 used to run on its own:
 *   boost off 3 s -> 30 V on -> [hold 3 s, ramp to 12.5 V in 3 s, off 3 s,
 *   on + ramp to 30 V in 3 s] forever.
 */
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/* CH32V003 register map */
#define FAN_REG_TARGET_V 0x00
#define FAN_REG_LIMIT_V  0x04
#define FAN_REG_ENABLE   0x08

#define FAN_ENABLE_BOOST BIT(0)

/* Routine parameters, same as the old CH32V003 demo */
#define HIGH_VOLTAGE_V   30.0f
#define LOW_VOLTAGE_V    12.5f /* lowest the divider can reach */
#define VOLTAGE_LIMIT_V  30.0f
#define RAMP_STEP_MS     10

static const struct i2c_dt_spec fan = I2C_DT_SPEC_GET(DT_NODELABEL(fan_ctrl));

/* Register + float sent in one transaction, so the slave never sees half a value */
static int fan_write_float(uint8_t reg, float value)
{
	uint8_t buf[5];
	uint32_t raw;

	memcpy(&raw, &value, sizeof(raw));
	buf[0] = reg;
	sys_put_le32(raw, &buf[1]);

	return i2c_write_dt(&fan, buf, sizeof(buf));
}

static int fan_read_float(uint8_t reg, float *value)
{
	uint8_t buf[4];
	uint32_t raw;
	int ret;

	ret = i2c_write_read_dt(&fan, &reg, 1, buf, sizeof(buf));
	if (ret == 0) {
		raw = sys_get_le32(buf);
		memcpy(value, &raw, sizeof(*value));
	}
	return ret;
}

static int fan_set_voltage(float volts)
{
	int ret = fan_write_float(FAN_REG_TARGET_V, volts);

	if (ret < 0) {
		LOG_WRN("set voltage %d mV failed: %d", (int)(volts * 1000.0f), ret);
	}
	return ret;
}

static int fan_set_enable(bool on)
{
	int ret = i2c_reg_write_byte_dt(&fan, FAN_REG_ENABLE, on ? FAN_ENABLE_BOOST : 0);

	if (ret < 0) {
		LOG_WRN("set enable %d failed: %d", on, ret);
	}
	return ret;
}

/* Linear ramp, one setpoint every RAMP_STEP_MS */
static void fan_ramp(float from, float to, uint32_t duration_ms)
{
	uint32_t steps = duration_ms / RAMP_STEP_MS;

	for (uint32_t i = 1; i <= steps; i++) {
		fan_set_voltage(from + (to - from) * (float)i / (float)steps);
		k_msleep(RAMP_STEP_MS);
	}
	fan_set_voltage(to);
}

int main(void)
{
	float readback;

	if (!i2c_is_ready_dt(&fan)) {
		LOG_ERR("I2C bus %s is not ready", fan.bus->name);
		return 0;
	}

	/* Startup: limit, boost off for 3 s */
	fan_write_float(FAN_REG_LIMIT_V, VOLTAGE_LIMIT_V);
	fan_set_enable(false);
	k_msleep(3000);

	fan_set_voltage(HIGH_VOLTAGE_V);
	if (fan_read_float(FAN_REG_TARGET_V, &readback) == 0) {
		LOG_INF("CH32V003 target: %d mV", (int)(readback * 1000.0f));
	}
	fan_set_enable(true);

	while (1) {
		/* On for 3 s */
		k_msleep(3000);

		/* Ramp down in 3 s, then cut the boost */
		LOG_INF("ramp down");
		fan_ramp(HIGH_VOLTAGE_V, LOW_VOLTAGE_V, 3000);
		fan_set_enable(false);

		/* Off for 3 s */
		k_msleep(3000);

		/* Ramp up in 3 s */
		LOG_INF("ramp up");
		fan_set_enable(true);
		fan_ramp(LOW_VOLTAGE_V, HIGH_VOLTAGE_V, 3000);
	}
}
