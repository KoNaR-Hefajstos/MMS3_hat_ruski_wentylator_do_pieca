#include "ch32fun.h"
#include <stdint.h>
#include <stdbool.h>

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

/* Pin definitions on Port C and Port D */
#define PIN_BOOST_EN        3   // PC3
#define PIN_SCK             5   // PC5
#define PIN_MOSI            6   // PC6
#define PIN_MISO            7   // PC7
#define PIN_CS              2   // PD2

/* ==========================================================================
 * SPI1 Helper Functions (Bare-Metal / ch32fun)
 * ========================================================================== */
static inline void spi_cs_low(void) {
    GPIOD->BCR = (1 << PIN_CS);
}

static inline void spi_cs_high(void) {
    GPIOD->BSHR = (1 << PIN_CS);
}

static uint8_t spi_transfer(uint8_t data) {
    // Wait until transmit buffer is empty (TXE)
    while (!(SPI1->STATR & SPI_STATR_TXE));
    SPI1->DATAR = data;
    // Wait until receive buffer is full (RXNE)
    while (!(SPI1->STATR & SPI_STATR_RXNE));
    return (uint8_t)SPI1->DATAR;
}

static void mcp4161_write(uint16_t step) {
    if (step > 256) {
        step = 256;
    }

    // MCP4161 16-bit command frame for Wiper 0 write:
    // Byte 0: [Address (0000) | Command (00) | D9 D8]
    // Byte 1: [D7 .. D0]
    uint8_t cmd_byte  = (uint8_t)((step >> 8) & 0x01);
    uint8_t data_byte = (uint8_t)(step & 0xFF);

    spi_cs_low();
    spi_transfer(cmd_byte);
    spi_transfer(data_byte);
    while (SPI1->STATR & SPI_STATR_BSY);    // Wait until transmission completes
    spi_cs_high();
}

/* ==========================================================================
 * Hardware Initialization
 * ========================================================================== */
static inline void boost_off(void) {
    GPIOC->BCR = (1 << PIN_BOOST_EN);
}

static inline void boost_on(void) {
    GPIOC->BSHR = (1 << PIN_BOOST_EN);
}

// Force Boost EN (PC3) LOW as 10MHz Push-Pull Output. Safe to call before SystemInit().
void boost_en_init(void) {
    RCC->APB2PCENR |= RCC_APB2Periph_GPIOC;
    boost_off();                            // Output latch LOW before the pin becomes an output
    GPIOC->CFGLR &= ~(0xF << (PIN_BOOST_EN * 4));
    GPIOC->CFGLR |=  (GPIO_Speed_10MHz | GPIO_CNF_OUT_PP) << (PIN_BOOST_EN * 4);
    boost_off();
}

void hardware_init(void) {
    // 1. Enable APB2 peripheral clocks: GPIOC, GPIOD, and SPI1
    RCC->APB2PCENR |= RCC_APB2Periph_GPIOC | RCC_APB2Periph_GPIOD | RCC_APB2Periph_SPI1;

    // 2. Configure CS (PD2) as Output Push-Pull, default HIGH (deselected)
    GPIOD->BSHR = (1 << PIN_CS);
    GPIOD->CFGLR &= ~(0xF << (PIN_CS * 4));
    GPIOD->CFGLR |=  (GPIO_Speed_10MHz | GPIO_CNF_OUT_PP) << (PIN_CS * 4);
    GPIOD->BSHR = (1 << PIN_CS);

    // 3. Configure SPI Pins on Port C:
    //    PC5 (SCK)  -> Alternate Function Output Push-Pull
    //    PC6 (MOSI) -> Alternate Function Output Push-Pull
    //    PC7 (MISO) -> Floating Input
    GPIOC->CFGLR &= ~( (0xF << (PIN_SCK * 4)) | (0xF << (PIN_MOSI * 4)) | (0xF << (PIN_MISO * 4)) );
    GPIOC->CFGLR |=  ( (GPIO_Speed_10MHz | GPIO_CNF_OUT_PP_AF) << (PIN_SCK * 4) ) |
                     ( (GPIO_Speed_10MHz | GPIO_CNF_OUT_PP_AF) << (PIN_MOSI * 4) ) |
                     ( (GPIO_CNF_IN_FLOATING)                   << (PIN_MISO * 4) );

    // 4. Setup SPI1: Master mode, Mode 0,0, Software NSS, Prescaler = 8 (~6 MHz clock)
    SPI1->CTLR1 = SPI_CTLR1_MSTR |
                  SPI_CTLR1_SSM  |
                  SPI_CTLR1_SSI  |
                  SPI_CTLR1_BR_1 |          // PCLK / 8
                  SPI_CTLR1_SPE;            // Enable SPI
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
 * Voltage Ramp (linear, updates the digipot every RAMP_STEP_MS)
 * ========================================================================== */
#define RAMP_STEP_MS        10

static void ramp_voltage_mv(uint32_t from_mv, uint32_t to_mv, uint32_t duration_ms) {
    uint32_t steps = duration_ms / RAMP_STEP_MS;
    int32_t  span  = (int32_t)to_mv - (int32_t)from_mv;

    for (uint32_t i = 1; i <= steps; i++) {
        uint32_t v = (uint32_t)((int32_t)from_mv + span * (int32_t)i / (int32_t)steps);
        set_target_voltage_mv(v);
        Delay_Ms(RAMP_STEP_MS);
    }
    set_target_voltage_mv(to_mv);
}

/* ==========================================================================
 * 2) Main Routine
 * ========================================================================== */
#define HIGH_VOLTAGE_MV     MAXIMUM_OUTPUT_VOLTAGE_MV   // full power = 30.0V
#define LOW_VOLTAGE_MV      MIN_TARGET_MV               // 12V requested, ~12.5V is the lowest the divider can reach

int main(void) {
    // Instantly turn OFF the boost from boost EN (before anything else, even clock setup)
    boost_en_init();

    // Initialize system clock (48 MHz) via ch32fun
    SystemInit();
    hardware_init();

    // Startup: keep the boost off for 3 seconds
    Delay_Ms(3000);

    set_target_voltage_mv(HIGH_VOLTAGE_MV);
    boost_on();

    while (1) {
        // On for 3s
        Delay_Ms(3000);

        // Ramp to off in 3s, then cut the boost
        ramp_voltage_mv(HIGH_VOLTAGE_MV, LOW_VOLTAGE_MV, 3000);
        boost_off();

        // Off for 3s
        Delay_Ms(3000);

        // Ramp to on in 3s
        boost_on();
        ramp_voltage_mv(LOW_VOLTAGE_MV, HIGH_VOLTAGE_MV, 3000);
    }
}
