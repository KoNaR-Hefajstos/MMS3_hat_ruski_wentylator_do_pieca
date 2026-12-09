Your job is to make software for CH32V003 MCU. This is first part of software
Pinout:
Boost_EN, PC3 -> Enable pin of boost converter
SPI (You are master)
    MISO - PC7
    MOSI - PC6 
    SCK  - PC5
    CS   - PD2
To spi there is connected MCP4161-502E/SN SPI programable pot

The feedback of boost converter (XL6019E1) is connected as such
Boost_Out - 56k - Feedback pin - 1k - 220 ohm - programable pot -GND
programable pot is connected across (P0B) and (shorted P0W, P0A)

Your job is to
1) write function to set target voltage. Make it unable to set it above maximum_output_voltage = 30V
2) implement main as such
- start
- instatnly turn OFF the boost from boost EN
- set output voltage to 24V
- wait 3s
- turn the boost ON


Use CH32Fun

