#ifndef ROUND_BOARD_CONFIG_H
#define ROUND_BOARD_CONFIG_H

/* ESP32-2424S012C-I board wiring; verify the exact board revision before use. */
#define ROUND_LCD_WIDTH 240
#define ROUND_LCD_HEIGHT 240
#define ROUND_LCD_SCLK_GPIO 6
#define ROUND_LCD_MOSI_GPIO 7
#define ROUND_LCD_DC_GPIO 2
#define ROUND_LCD_CS_GPIO 10
#define ROUND_LCD_BL_GPIO 3

/* CST816S/D capacitive touch controller. GPIO0 is its active-low IRQ. */
#define ROUND_TOUCH_SDA_GPIO 4
#define ROUND_TOUCH_SCL_GPIO 5
#define ROUND_TOUCH_RST_GPIO 1
#define ROUND_TOUCH_INT_GPIO 0
#define ROUND_TOUCH_I2C_ADDRESS 0x15

/* P1 exposes UART0 pins as GPIO. The USB console uses GPIO18/19 instead.
 * Confirm P1's 3V3 pin with a meter before powering the external MPU-6050. */
#define ROUND_MPU_SDA_GPIO 20
#define ROUND_MPU_SCL_GPIO 21

/* How the MPU is stuck behind the screen: the signed chip axis pointing to the
 * screen's right, to its top edge, and out of the glass toward the viewer.
 * 1=X, 2=Y, 3=Z, negative for the opposite direction. Hold BOOT for one
 * second to open the orientation check, which measures these three. */
#define ROUND_MPU_AXIS_RIGHT -2
#define ROUND_MPU_AXIS_UP -1
#define ROUND_MPU_AXIS_OUT -3

/* Show the charging face while a computer is on the USB port. The board cannot sense
 * the battery or the charger, and USB-Serial/JTAG only notices a host that sends
 * start-of-frame packets, so a wall charger or power bank does not count.
 * Set to 0 while developing, or the face stays on "charging" all the time. */
#define ROUND_CHARGE_ON_USB 1

/* A short press of BOOT shows the next emotion for 4 seconds, to look at them one by one
 * (happy, surprised, ... charging, dizzy). Off by default: it is a development tool. */
#define ROUND_BOOT_PREVIEW 0

/* Saving the battery while the pet sleeps: dim when sleepy, dimmer when asleep, then the
 * backlight goes off; any movement wakes it (the wake-up face brings it back). */
#define ROUND_BL_SLEEPY 140
#define ROUND_BL_ASLEEP 40
#define ROUND_BL_OFF_AFTER_MS 120000U

/* Log every accelerometer reading with the gesture counters (about 20 lines a second), to tune
 * the thresholds of fall, spin, rock and shake against real movements. */
#define ROUND_DEBUG_MOTION 0

/* How long the board must lie untouched before it gets lonely (sad face, screen dim). When it
 * is picked up it is happy first. Shorten it (say 60000U) to see the face quickly. */
#define ROUND_LONELY_AFTER_MS 3600000U

/* On-board BOOT button. A strapping pin: never hold it during reset. */
#define ROUND_BUTTON_GPIO 9

#endif
