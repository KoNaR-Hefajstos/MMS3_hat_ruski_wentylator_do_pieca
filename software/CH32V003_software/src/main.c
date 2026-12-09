#include "ch32fun.h"
#include "i2c_slave.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* ==========================================================================
 * Circuit & Safety Constants
 * ========================================================================== */
#define XL6019_VFB_MV       1250        // 1.25V internal reference in mV
#define R_TOP_OHM           56000       // 56k Ohm top feedback resistor
#define R_FIXED_BOT_OHM     1220        // 1k + 220 = 1220 Ohm fixed bottom resistors
#define POT_R_AB_OHM        5000        // MCP4161 end-to-end nominal resistance (5k)
#define POT_R_WIPER_OHM     75          // Wiper internal resistance (~75 Ohm)

#define MAXIMUM_OUTPUT_VOLTAGE_MV  30000   // 30.0V absolute maximum, requests above are rejected
#define MIN_TARGET_MV       12500       // ~12.5V physical bottom limit (pot at full scale)

/* Pins (SPI1 uses its fixed pins: SCK = PC5, MOSI = PC6, MISO = PC7) */
#define PIN_BOOST_EN        PC3
#define PIN_CS              PD2

/* ==========================================================================
 * SPI1 via ch32fun's ch32v003_SPI.h extralib
 * ========================================================================== */
#define CH32V003_SPI_SPEED_HZ               6000000     // library divider math gives ~3 MHz real, MCP4161 max is 10 MHz
#define CH32V003_SPI_DIRECTION_2LINE_TXRX
#define CH32V003_SPI_CLK_MODE_POL0_PHA0                 // MCP4161 SPI mode 0,0
#define CH32V003_SPI_NSS_SOFTWARE_ANY_MANUAL            // CS on PD2, driven below
#define CH32V003_SPI_IMPLEMENTATION
#include "ch32v003_SPI.h"

static void mcp4161_write(uint16_t step) {
    if (step > 256) {
        step = 256;
    }

    // MCP4161 16-bit command frame for Wiper 0 write:
    // Byte 0: [Address (0000) | Command (00) | D9 D8]
    // Byte 1: [D7 .. D0]
    uint8_t cmd_byte  = (uint8_t)((step >> 8) & 0x01);
    uint8_t data_byte = (uint8_t)(step & 0xFF);

    funDigitalWrite(PIN_CS, FUN_LOW);
    SPI_transfer_8(cmd_byte);
    SPI_transfer_8(data_byte);
    SPI_wait_transmit_finished();
    funDigitalWrite(PIN_CS, FUN_HIGH);
}

/* ==========================================================================
 * Hardware Initialization
 * ========================================================================== */
static inline void boost_off(void) {
    funDigitalWrite(PIN_BOOST_EN, FUN_LOW);
}

static inline void boost_on(void) {
    funDigitalWrite(PIN_BOOST_EN, FUN_HIGH);
}

// Force Boost EN (PC3) LOW as push-pull output. Safe to call before SystemInit().
void boost_en_init(void) {
    funGpioInitAll();
    boost_off();                            // Output latch LOW before the pin becomes an output
    funPinMode(PIN_BOOST_EN, GPIO_CFGLR_OUT_10Mhz_PP);
}

void hardware_init(void) {
    funGpioInitAll();

    // CS (PD2) push-pull output, idle HIGH (deselected)
    funDigitalWrite(PIN_CS, FUN_HIGH);
    funPinMode(PIN_CS, GPIO_CFGLR_OUT_10Mhz_PP);

    // SPI1 master, mode 0,0, pins PC5/PC6/PC7 set up by the library
    SPI_init();
    SPI_begin_8();
}

/* ==========================================================================
 * 1) Set Target Voltage Function (never above MAXIMUM_OUTPUT_VOLTAGE_MV)
 *    Returns false and leaves the digipot untouched if target is out of range.
 * ========================================================================== */
bool set_target_voltage_mv(uint32_t target_mv) {
    // Safety: refuse anything above 30.0V (or below what the divider can reach)
    if (target_mv > MAXIMUM_OUTPUT_VOLTAGE_MV || target_mv < MIN_TARGET_MV) {
        return false;
    }

    /*
     * V_out = V_fb * (1 + R_top / R_bot)
     * (V_out / V_fb) - 1 = R_top / R_bot
     * R_bot = R_top * V_fb / (V_out - V_fb)
     *
     * Done with 64-bit integer arithmetic to eliminate slow software float
     * emulation on the RV32EC core while avoiding overflow:
     */
    uint32_t delta_v = target_mv - XL6019_VFB_MV;
    uint32_t r_bot_required = (uint32_t)(((uint64_t)R_TOP_OHM * XL6019_VFB_MV) / delta_v);

    if (r_bot_required < R_FIXED_BOT_OHM) {
        r_bot_required = R_FIXED_BOT_OHM;
    }

    uint32_t r_pot_required = r_bot_required - R_FIXED_BOT_OHM;

    int32_t r_bw = (int32_t)r_pot_required - POT_R_WIPER_OHM;
    if (r_bw < 0) {
        r_bw = 0;
    }

    // Step D = ceil((R_bw / 5000) * 256). Rounding up means more bottom resistance,
    // so the nominal output is always <= target (never overshoots the 30V limit).
    int32_t step = (int32_t)(((uint32_t)r_bw * 256 + (POT_R_AB_OHM - 1)) / POT_R_AB_OHM);

    // Hard bounds check
    if (step < 0)   step = 0;
    if (step > 256) step = 256;

    mcp4161_write((uint16_t)step);
    return true;
}


/* ==========================================================================
 * I2C Slave Interface (device "konar,ch32v003_as_i2c_slave")
 *
 * Register map, multi-byte values are little-endian:
 *   0x00  TARGET_V  float32  RW  Output voltage setpoint [V].
 *                                Accepted: 12.0 .. LIMIT_V. Values below the
 *                                ~12.5 V the divider can reach are raised to it.
 *   0x04  LIMIT_V   float32  RW  Maximum allowed setpoint [V].
 *                                Accepted: 12.0 .. 30.0 (hard limit).
 *                                Lowering it below TARGET_V pulls TARGET_V down.
 *   0x08  ENABLE    uint8    RW  bit0 = boost converter EN (PC3).
 *
 * A float only takes effect when all 4 of its bytes come in one write
 * transaction. Rejected or partial writes leave the old value in place;
 * after every write the registers are refreshed with the values in use,
 * so reading them back shows what was actually applied.
 * ========================================================================== */
#define I2C_SLAVE_ADDRESS   0x42

#define REG_TARGET_V        0x00
#define REG_LIMIT_V         0x04
#define REG_ENABLE          0x08
#define REG_COUNT           9

#define ENABLE_BOOST        (1u << 0)

#define MIN_REQUEST_V       12.0f
#define HARD_LIMIT_V        (MAXIMUM_OUTPUT_VOLTAGE_MV / 1000.0f)

static volatile uint8_t i2c_regs[REG_COUNT];

static float   target_v = MIN_TARGET_MV / 1000.0f;    // in use
static float   limit_v  = HARD_LIMIT_V;               // in use
static uint8_t enable   = 0;                          // in use

static float reg_get_float(uint8_t reg) {
    uint8_t raw[4];
    for (int i = 0; i < 4; i++) raw[i] = i2c_regs[reg + i];
    float v;
    memcpy(&v, raw, sizeof(v));
    return v;
}

static void reg_put_float(uint8_t reg, float v) {
    uint8_t raw[4];
    memcpy(raw, &v, sizeof(v));
    for (int i = 0; i < 4; i++) i2c_regs[reg + i] = raw[i];
}

// Publish the values in use, also undoing rejected or partial writes
static void publish_registers(void) {
    reg_put_float(REG_TARGET_V, target_v);
    reg_put_float(REG_LIMIT_V, limit_v);
    i2c_regs[REG_ENABLE] = enable;
}

static void apply_target(float v) {
    // Written so that NaN fails the check
    if (!(v >= MIN_REQUEST_V && v <= limit_v)) {
        return;
    }
    uint32_t mv = (uint32_t)(v * 1000.0f + 0.5f);
    if (mv < MIN_TARGET_MV) {
        mv = MIN_TARGET_MV;                 // physical bottom of the divider
    }
    if (set_target_voltage_mv(mv)) {
        target_v = mv / 1000.0f;
    }
}

static void apply_limit(float v) {
    if (!(v >= MIN_REQUEST_V && v <= HARD_LIMIT_V)) {
        return;
    }
    limit_v = v;
    if (target_v > limit_v) {
        apply_target(limit_v);
    }
}

static void apply_enable(uint8_t v) {
    enable = v & ENABLE_BOOST;
    if (enable & ENABLE_BOOST) {
        boost_on();
    } else {
        boost_off();
    }
}

// True when the write [reg, reg+len) covered the whole field
static bool write_covers(uint8_t reg, uint8_t len, uint8_t field, uint8_t size) {
    return reg <= field && (uint16_t)reg + len >= (uint16_t)field + size;
}

// Called from the I2C interrupt on STOP, after a write or a read
static void on_i2c_write(uint8_t reg, uint8_t length) {
    // Read transactions and pointer-only writes also end up here
    if (!i2c_slave_state.writing || length == 0) {
        return;
    }

    // Limit first, so one write of TARGET+LIMIT checks the target against the new limit
    if (write_covers(reg, length, REG_LIMIT_V, 4)) {
        apply_limit(reg_get_float(REG_LIMIT_V));
    }
    if (write_covers(reg, length, REG_TARGET_V, 4)) {
        apply_target(reg_get_float(REG_TARGET_V));
    }
    if (write_covers(reg, length, REG_ENABLE, 1)) {
        apply_enable(i2c_regs[REG_ENABLE]);
    }

    publish_registers();
}

static void i2c_slave_init(void) {
    funGpioInitAll();
    funPinMode(PC1, GPIO_CFGLR_OUT_10Mhz_AF_OD);   // SDA
    funPinMode(PC2, GPIO_CFGLR_OUT_10Mhz_AF_OD);   // SCL

    publish_registers();
    SetupI2CSlave(I2C_SLAVE_ADDRESS, i2c_regs, sizeof(i2c_regs), on_i2c_write, NULL, false);
}

/* ==========================================================================
 * Main
 * ========================================================================== */
int main(void) {
    // Instantly turn OFF the boost from boost EN (before anything else, even clock setup)
    boost_en_init();

    // Initialize system clock (48 MHz) via ch32fun
    SystemInit();
    hardware_init();

    // Boost stays off at the lowest setpoint until the master enables it
    set_target_voltage_mv(MIN_TARGET_MV);

    i2c_slave_init();

    while (1) {
        // Everything happens in the I2C interrupt
    }
}
