/**
 * @file    hw_test.h
 * @brief   Bench hardware test for the DDAQ board (built when DDAQ_HW_TEST = 1).
 *
 * Replaces the logger application with a firmware that exercises every part
 * of the board once at power-up, then keeps reporting live readings.
 * Turn it off with DDAQ_HW_TEST = 0 in ddaq_config.h to get the logger back.
 *
 * ---- What is tested at power-up (one-shot) -------------------------------
 *   #  Test          Pass condition
 *   1  CLOCK         HSE + PLL locked, SYSCLK = 170 MHz, HSI48 (USB clock) ready
 *   2  TIM6          update rate 1000 Hz (+-1 %)
 *   3  TIM2          counts at 10 MHz (+-1 %)
 *   4  ADS8688       SPI1 works, every program register reads back what was written
 *   5  AUX_ADC       ADC2/ADC3 calibrate and convert AI8 (PC5) and AI9 (PE8)
 *   6  VDDA          3.3 V analog rail measured via VREFINT is 3.10..3.50 V
 *   7  CAN1          FDCAN1 internal loopback + U3 transceiver echo (see below)
 *   8  CAN2          FDCAN2 internal loopback + U8 transceiver echo
 *   9  CAN_CROSS     CAN1 <-> CAN2 over a cable (skipped unless HWT_CAN_CROSS_CABLE = 1)
 *  10  SD_CARD       card powers up, initialises, reports a capacity, sector 0 ends in 55 AA
 *  11  SD_FATFS      FAT mounts, 256 KB file written + read back + verified, report written
 *  12  USB           with a cable to a PC: the host resets the bus, sends SETUP packets
 *                    and start-of-frame packets (the CRS locks HSI48 to them). There is
 *                    no USB device stack, so the PC then says "device descriptor request
 *                    failed" - that is expected. Skipped while VBUS (PA9) is low;
 *                    plugging the cable in later runs the test then.
 *
 *   Transceiver echo: one frame is sent in normal mode with retransmission
 *   off. A CAN transceiver copies the bus back to RXD, so with no other node
 *   on the bus the controller must see an ACK error and nothing else. An
 *   ACK from another node (USB-CAN adapter, other DDAQ) also passes.
 *   hwt.can_lec: 0 none (ACKed), 3 ACK error (OK, alone on the bus),
 *   4/5 bit error (TXD/RXD/transceiver broken), 7 nothing happened (RXD stuck).
 *
 * ---- What needs a person (live values, watch `hwt` in the debugger) ------
 *   LEDs        at boot each LED lights alone for 0.3 s: CAN (yellow),
 *               FAULT (red), STATUS (green), then all three together
 *   Node ID     hwt.node_id: bridge JP3 / JP4 and watch it change (node_id_read())
 *   SD detect   hwt.sd_cd_pin: raw PD8 level, insert/remove the card and
 *               watch it change (hwt.sd_cd_changes counts the changes)
 *   USB         hwt.vbus_pin (1 with a cable), usb_resets, usb_setups, usb_sof_seen
 *   AI0..AI7    hwt.ai_mv[]: apply known voltages, check every channel lands
 *               in the right slot (TODO(T10) in ads8688.c).
 *               hwt.ai_eng[] = sensors_ai_value() with the sensor_cfg table
 *   AI8, AI9    hwt.aux_mv[]: connector volts (divider 10k/15k removed)
 *   FREQ1..4    hwt.freq_hz[] = freq_in_get_hz(): feed a square wave
 *   CAN         send any frame with ID 0x7E0 -> the board answers 0x7E1
 *               with the same data on the same bus
 *
 * ---- How to read the result -----------------------------------------------
 *   LEDs      STATUS steady on      = tests running
 *             STATUS 1 Hz blink     = tests done, live mode
 *             FAULT off             = every test passed (or skipped)
 *             FAULT blinks N times  = test #N above is the first failure
 *             CAN flash             = a frame was received
 *             all LEDs fast blink   = Error_Handler() (e.g. the HSE crystal did not start)
 *   Debugger  add `hwt` to Live Expressions (STM32CubeIDE)
 *   SD card   HWTEST.TXT on the card holds the full power-up report
 *   CAN       status frames on both buses, 500 kbit/s, 11-bit IDs, 10 Hz each:
 *     0x7F0  [0..1] pass mask  [2..3] fail mask (bit n = test n+1, LE)
 *            [4] node ID  [5] inputs: b0 SD_CD pin, b1 card present,
 *                b2 VBUS, b3 NODE_ID0 pin, b4 NODE_ID1 pin  [6..7] uptime s
 *     0x7F1  AI0..AI3 raw ADS8688 codes, uint16 LE
 *     0x7F2  AI4..AI7 raw ADS8688 codes, uint16 LE
 *     0x7F3  [0..1] AI8 mV  [2..3] AI9 mV  [4..5] VDDA mV  [6..7] update count
 *     0x7F4  FREQ1..FREQ4 in 0.1 Hz, uint16 LE
 */
#ifndef HW_TEST_H
#define HW_TEST_H

#include <stdint.h>
#include "ddaq_config.h"

/* 1 = CAN1H-CAN2H and CAN1L-CAN2L are wired together (one 120R across the
 * pair is enough) so frames are sent from each bus to the other. */
#ifndef HWT_CAN_CROSS_CABLE
#define HWT_CAN_CROSS_CABLE   0u
#endif

/* CAN IDs used by the test firmware */
#define HWT_CAN_ID_PING       0x7E0u   /* received: answer with HWT_CAN_ID_PONG  */
#define HWT_CAN_ID_PONG       0x7E1u
#define HWT_CAN_ID_SELFTEST   0x7E5u   /* loopback / echo test frames           */
#define HWT_CAN_ID_CROSS_1TO2 0x7E6u
#define HWT_CAN_ID_CROSS_2TO1 0x7E7u
#define HWT_CAN_ID_STATUS     0x7F0u   /* 0x7F0..0x7F4, see the table above      */

typedef enum {
    HWT_NOT_RUN = 0,
    HWT_PASS,
    HWT_FAIL,
    HWT_SKIP,
} hwt_result_t;

typedef enum {
    HWT_TEST_CLOCK = 0,
    HWT_TEST_TIM6,
    HWT_TEST_TIM2,
    HWT_TEST_ADS8688,
    HWT_TEST_AUX_ADC,
    HWT_TEST_VDDA,
    HWT_TEST_CAN1,
    HWT_TEST_CAN2,
    HWT_TEST_CAN_CROSS,
    HWT_TEST_SD_CARD,
    HWT_TEST_SD_FATFS,
    HWT_TEST_USB,
    HWT_TEST_COUNT
} hwt_test_t;

typedef struct {
    /* ---- One-shot results ------------------------------------------------ */
    hwt_result_t result[HWT_TEST_COUNT];
    uint8_t      done;                 /* 1 once the power-up tests have run   */
    uint8_t      fail_count;
    uint8_t      first_fail;           /* test number 1..12, 0 = none failed   */

    /* Details for diagnosing a failure */
    uint32_t sysclk_hz;
    uint32_t tim6_hz;
    uint32_t tim2_hz;
    uint8_t  ads_init_status;          /* ads8688_status_t from ads8688_init() */
    uint8_t  ads_reg[10];              /* read back: 0x01, 0x02, 0x05..0x0C    */
    uint8_t  ads_reg_expected[10];
    uint32_t ads_read_us;              /* time for one ads8688_read_all()      */
    uint32_t aux_read_us;              /* time for one AI8 + AI9 conversion    */
    uint16_t vrefint_raw;
    uint16_t vdda_mv;
    uint8_t  can_loop_ok[2];           /* internal loopback frames received (of 4) */
    uint8_t  can_lec[2];               /* last error code after the echo test  */
    uint8_t  can_acked[2];             /* 1 = another node ACKed the echo frame */
    uint8_t  sd_init_status;           /* sd_status_t from sd_spi_init()       */
    uint32_t sd_sectors;               /* capacity in 512-byte sectors         */
    uint32_t sd_mb;
    uint8_t  sd_sig_ok;                /* sector 0 ends in 0x55 0xAA           */
    uint8_t  sd_fresult;               /* FatFs FRESULT of the failing step    */
    uint8_t  sd_step;                  /* 1 mount 2 open 3 write 4 read 5 verify 6 report */
    uint8_t  sd_cd_suspect;            /* card answers but PD8 says "no card": flip SD_CD_CARD_IN_LEVEL */
    uint32_t sd_write_kbps;            /* KiB/s through FatFs                   */
    uint32_t sd_read_kbps;
    uint32_t usb_resets;               /* USB bus resets from the host          */
    uint32_t usb_setups;               /* SETUP packets received on EP0         */
    uint8_t  usb_sof_seen;             /* CRS saw start-of-frame packets        */
    uint8_t  usb_last_setup[8];        /* first is normally 80 06 00 01 00 00 40 00 */

    /* ---- Live values (refreshed every 100 ms) ---------------------------- */
    uint32_t loops;                    /* 100 ms updates since the tests ended */
    uint8_t  node_id;                  /* node_id_read(), 0..3                  */
    uint8_t  node_id_pins;             /* raw: b0 = PC0 (JP3), b1 = PC1 (JP4)   */
    uint8_t  sd_cd_pin;                /* raw PD8 level                          */
    uint8_t  sd_present;               /* sd_spi_card_present()                  */
    uint32_t sd_cd_changes;
    uint8_t  vbus_pin;                 /* PA9                                    */
    uint16_t ai_raw[DDAQ_NUM_AI];
    int32_t  ai_mv[DDAQ_NUM_AI];       /* at the ADS8688 pin, range from sensor_cfg */
    float    ai_eng[DDAQ_NUM_AI];      /* sensors_ai_value(): psi, mm ...        */
    uint32_t ai_errors;
    uint16_t aux_raw[DDAQ_NUM_AUX];    /* 16x averaged 12-bit codes              */
    int32_t  aux_mv[DDAQ_NUM_AUX];     /* at the connector                       */
    uint32_t freq_period[DDAQ_NUM_FREQ];
    float    freq_hz[DDAQ_NUM_FREQ];   /* freq_in_get_hz(), 0 = stopped          */
    uint32_t can_rx[2];
    uint32_t can_last_rx_id[2];
    uint32_t can_tx_queued[2];
    uint32_t can_tx_dropped[2];        /* TX FIFO was full (nobody ACKs)         */
    uint8_t  can_tec[2];               /* transmit error counter                 */
    uint8_t  can_rec[2];               /* receive error counter                  */
    uint32_t can_bus_off[2];           /* bus-off events (recovered automatically) */
} hw_test_t;

/** Everything the test has found. Watch it in the debugger. */
extern hw_test_t hwt;

/** Run every power-up test. Call once after the CubeMX init functions. */
void hw_test_init(void);

/** Live readings, CAN reports, USB and LEDs. Call forever from the main loop. */
void hw_test_loop(void);

#endif /* HW_TEST_H */
