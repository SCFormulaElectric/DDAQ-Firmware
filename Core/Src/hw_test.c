/**
 * @file    hw_test.c
 * @brief   Bench hardware test. See hw_test.h for what is tested and how to read it.
 *
 * Uses the normal drivers wherever they exist (ads8688, sd_spi, FatFs, can_bus,
 * freq_in, board_io, sensors) so the test also exercises the team's code.
 * Only the MCU ADC (TODO(T3)) and the USB check are done locally here.
 */
#include "ddaq_config.h"

#if DDAQ_HW_TEST

#include "hw_test.h"
#include <string.h>
#include "main.h"
#include "adc.h"
#include "tim.h"
#include "fdcan.h"
#include "usb.h"
#include "ads8688.h"
#include "freq_in.h"
#include "can_bus.h"
#include "sd_spi.h"
#include "sensors.h"
#include "board_io.h"
#include "app_fatfs.h"
#include "ff.h"

hw_test_t hwt;

static const char *const test_name[HWT_TEST_COUNT] = {
    "CLOCK", "TIM6", "TIM2", "ADS8688", "AUX_ADC", "VDDA",
    "CAN1", "CAN2", "CAN_CROSS", "SD_CARD", "SD_FATFS", "USB",
};
static const char *const result_name[] = { "not run", "PASS", "FAIL", "skip" };

/* ========================================================================
 * Helpers
 * ======================================================================== */

static void dwt_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static uint32_t cycles_to_us(uint32_t cycles)
{
    return cycles / (SystemCoreClock / 1000000u);
}

static void wait_tick_edge(void)
{
    uint32_t t = HAL_GetTick();
    while (HAL_GetTick() == t) { }
}

static void put_u16(uint8_t *p, uint32_t v)
{
    if (v > 0xFFFFu) v = 0xFFFFu;
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void summarise(void)
{
    hwt.fail_count = 0;
    hwt.first_fail = 0;
    for (uint8_t i = 0; i < HWT_TEST_COUNT; i++) {
        if (hwt.result[i] == HWT_FAIL) {
            hwt.fail_count++;
            if (hwt.first_fail == 0u) hwt.first_fail = (uint8_t)(i + 1u);
        }
    }
}

static void leds_all(uint8_t on)
{
    leds_set(LED_CAN, on);
    leds_set(LED_FAULT, on);
    leds_set(LED_STAT, on);
}

/* Each LED alone, then all together: a person checks colour and position. */
static void led_walk(void)
{
    const led_t order[3] = { LED_CAN, LED_FAULT, LED_STAT };
    for (uint8_t i = 0; i < 3u; i++) {
        leds_all(0);
        leds_set(order[i], 1);
        HAL_Delay(300);
    }
    leds_all(1);
    HAL_Delay(300);
    leds_all(0);
}

/* ========================================================================
 * 1-3: clocks and timers
 * ======================================================================== */

static void test_clock(void)
{
    hwt.sysclk_hz = HAL_RCC_GetSysClockFreq();
    uint8_t ok = __HAL_RCC_GET_FLAG(RCC_FLAG_HSERDY)
              && __HAL_RCC_GET_FLAG(RCC_FLAG_PLLRDY)
              && __HAL_RCC_GET_FLAG(RCC_FLAG_HSI48RDY)
              && (__HAL_RCC_GET_SYSCLK_SOURCE() == RCC_SYSCLKSOURCE_STATUS_PLLCLK)
              && (hwt.sysclk_hz == 170000000u);
    hwt.result[HWT_TEST_CLOCK] = ok ? HWT_PASS : HWT_FAIL;
}

/* Count TIM6 update events for 200 ms (polled, no interrupt). */
static void test_tim6(void)
{
    uint32_t n = 0;
    if (HAL_TIM_Base_Start(&htim6) == HAL_OK) {
        wait_tick_edge();
        __HAL_TIM_CLEAR_FLAG(&htim6, TIM_FLAG_UPDATE);
        uint32_t t0 = HAL_GetTick();
        while ((HAL_GetTick() - t0) < 200u) {
            if (__HAL_TIM_GET_FLAG(&htim6, TIM_FLAG_UPDATE)) {
                __HAL_TIM_CLEAR_FLAG(&htim6, TIM_FLAG_UPDATE);
                n++;
            }
        }
        HAL_TIM_Base_Stop(&htim6);
    }
    hwt.tim6_hz = n * 5u;
    hwt.result[HWT_TEST_TIM6] = (hwt.tim6_hz >= 990u && hwt.tim6_hz <= 1010u) ? HWT_PASS : HWT_FAIL;
}

/* TIM2 is already running (freq_in_start()); count its ticks over 100 ms. */
static void test_tim2(void)
{
    wait_tick_edge();
    uint32_t c0 = __HAL_TIM_GET_COUNTER(&htim2);
    uint32_t t0 = HAL_GetTick();
    while ((HAL_GetTick() - t0) < 100u) { }
    uint32_t c1 = __HAL_TIM_GET_COUNTER(&htim2);
    hwt.tim2_hz = (c1 - c0) * 10u;
    hwt.result[HWT_TEST_TIM2] =
        (hwt.tim2_hz >= 9900000u && hwt.tim2_hz <= 10100000u) ? HWT_PASS : HWT_FAIL;
}

/* ========================================================================
 * 4: ADS8688 on SPI1
 * ======================================================================== */

static void test_ads8688(void)
{
    ads8688_range_t ranges[DDAQ_NUM_AI];
    for (uint8_t ch = 0; ch < DDAQ_NUM_AI; ch++) ranges[ch] = sensor_cfg[ch].range;

    ads8688_status_t st = ads8688_init(ranges);
    hwt.ads_init_status = (uint8_t)st;
    uint8_t ok = (st == ADS8688_OK);

    /* Read back every register written, even after a failure, for diagnosis. */
    static const uint8_t regs[10] = { 0x01, 0x02, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C };
    hwt.ads_reg_expected[0] = 0xFFu;   /* AUTO_SEQ_EN: all 8 channels */
    hwt.ads_reg_expected[1] = 0x00u;   /* CH_PWR_DN: all powered      */
    for (uint8_t ch = 0; ch < DDAQ_NUM_AI; ch++) hwt.ads_reg_expected[2u + ch] = (uint8_t)ranges[ch];

    for (uint8_t i = 0; i < 10u; i++) {
        uint8_t v = 0;
        if (ads8688_read_reg(regs[i], &v) != ADS8688_OK) ok = 0;
        hwt.ads_reg[i] = v;
        if (v != hwt.ads_reg_expected[i]) ok = 0;
    }

    /* Time one full scan: it runs at 1 kHz in the logger, so it must be well under 1 ms. */
    uint16_t ai[DDAQ_NUM_AI];
    uint32_t c0 = DWT->CYCCNT;
    st = ads8688_read_all(ai);
    hwt.ads_read_us = cycles_to_us(DWT->CYCCNT - c0);
    if (st != ADS8688_OK) ok = 0;

    hwt.result[HWT_TEST_ADS8688] = ok ? HWT_PASS : HWT_FAIL;
}

/* ========================================================================
 * 5-6: MCU ADC (AI8 on ADC2, AI9 and VREFINT on ADC3)
 * TODO(T3) will put the real aux_adc_* code in board_io.c; this is test-only.
 * ======================================================================== */

#define AUX_SAMPLING   ADC_SAMPLETIME_47CYCLES_5
#define AUX_AVERAGE    16u

static HAL_StatusTypeDef adc_channel(ADC_HandleTypeDef *h, uint32_t channel, uint32_t sampling)
{
    ADC_ChannelConfTypeDef c = {0};
    c.Channel      = channel;
    c.Rank         = ADC_REGULAR_RANK_1;
    c.SamplingTime = sampling;
    c.SingleDiff   = ADC_SINGLE_ENDED;
    c.OffsetNumber = ADC_OFFSET_NONE;
    c.Offset       = 0;
    return HAL_ADC_ConfigChannel(h, &c);
}

static uint8_t adc_convert(ADC_HandleTypeDef *h, uint16_t *out)
{
    if (HAL_ADC_Start(h) != HAL_OK) return 0;
    if (HAL_ADC_PollForConversion(h, 2) != HAL_OK) {
        HAL_ADC_Stop(h);
        return 0;
    }
    *out = (uint16_t)HAL_ADC_GetValue(h);
    return 1;
}

static uint8_t adc_average(ADC_HandleTypeDef *h, uint16_t *out)
{
    uint32_t sum = 0;
    uint16_t v;
    for (uint8_t i = 0; i < AUX_AVERAGE; i++) {
        if (!adc_convert(h, &v)) return 0;
        sum += v;
    }
    *out = (uint16_t)(sum / AUX_AVERAGE);
    return 1;
}

/* 12-bit code -> mV at the connector: pin = Vin * 15k / (10k + 15k). */
static int32_t aux_raw_to_mv(uint16_t raw)
{
    uint32_t vdda = hwt.vdda_mv ? hwt.vdda_mv : 3300u;
    return (int32_t)(((uint32_t)raw * vdda * 5u) / (4095u * 3u));
}

static void test_aux_adc(void)
{
    uint8_t ok = 1;
    uint16_t a = 0, b = 0;

    /* Calibration needs the ADC disabled; it is, straight after MX_ADCx_Init(). */
    if (HAL_ADCEx_Calibration_Start(&hadc2, ADC_SINGLE_ENDED) != HAL_OK) ok = 0;
    if (HAL_ADCEx_Calibration_Start(&hadc3, ADC_SINGLE_ENDED) != HAL_OK) ok = 0;
    if (adc_channel(&hadc2, ADC_CHANNEL_11, AUX_SAMPLING) != HAL_OK) ok = 0;
    if (adc_channel(&hadc3, ADC_CHANNEL_6, AUX_SAMPLING) != HAL_OK) ok = 0;

    uint32_t c0 = DWT->CYCCNT;
    if (!adc_convert(&hadc2, &a) || !adc_convert(&hadc3, &b)) ok = 0;
    hwt.aux_read_us = cycles_to_us(DWT->CYCCNT - c0);
    hwt.result[HWT_TEST_AUX_ADC] = ok ? HWT_PASS : HWT_FAIL;

    /* VDDA from the internal reference (ADC2 has no VREFINT, ADC3 does).
     * VREFINT needs >= 4 us sampling: 640.5 cycles at 42.5 MHz = 15 us. */
    uint16_t vref = 0;
    if (adc_channel(&hadc3, ADC_CHANNEL_VREFINT, ADC_SAMPLETIME_640CYCLES_5) == HAL_OK) {
        HAL_Delay(1);                              /* VREFINT buffer start-up */
        if (!adc_average(&hadc3, &vref)) vref = 0;
    }
    adc_channel(&hadc3, ADC_CHANNEL_6, AUX_SAMPLING);

    hwt.vrefint_raw = vref;
    hwt.vdda_mv = vref ? (uint16_t)__HAL_ADC_CALC_VREFANALOG_VOLTAGE(vref, ADC_RESOLUTION_12B) : 0u;
    hwt.result[HWT_TEST_VDDA] =
        (hwt.vdda_mv >= 3100u && hwt.vdda_mv <= 3500u) ? HWT_PASS : HWT_FAIL;
}

/* ========================================================================
 * 7-9: CAN
 * ======================================================================== */

static FDCAN_HandleTypeDef *can_h(uint8_t bus)
{
    return (bus == DDAQ_CAN_BUS_2) ? &hfdcan2 : &hfdcan1;
}

/* Re-initialise one bus in another mode and start it the way can_bus_init() does. */
static HAL_StatusTypeDef can_restart(uint8_t bus, uint32_t mode, FunctionalState auto_retx)
{
    FDCAN_HandleTypeDef *h = can_h(bus);
    if (HAL_FDCAN_DeInit(h) != HAL_OK) return HAL_ERROR;   /* also stops it */
    h->Init.Mode = mode;
    h->Init.AutoRetransmission = auto_retx;
    if (HAL_FDCAN_Init(h) != HAL_OK) return HAL_ERROR;
    if (HAL_FDCAN_ConfigGlobalFilter(h, FDCAN_ACCEPT_IN_RX_FIFO0, FDCAN_ACCEPT_IN_RX_FIFO0,
                                     FDCAN_REJECT_REMOTE, FDCAN_REJECT_REMOTE) != HAL_OK) return HAL_ERROR;
    if (HAL_FDCAN_ActivateNotification(h, FDCAN_IT_RX_FIFO0_NEW_MESSAGE, 0) != HAL_OK) return HAL_ERROR;
    return HAL_FDCAN_Start(h);
}

static HAL_StatusTypeDef can_send(uint8_t bus, uint32_t id, const uint8_t *data, uint8_t len,
                                  uint32_t *buffer_index)
{
    FDCAN_HandleTypeDef *h = can_h(bus);
    if (HAL_FDCAN_GetTxFifoFreeLevel(h) == 0u) return HAL_BUSY;

    FDCAN_TxHeaderTypeDef hdr = {0};
    hdr.Identifier          = id & 0x7FFu;
    hdr.IdType              = FDCAN_STANDARD_ID;
    hdr.TxFrameType         = FDCAN_DATA_FRAME;
    hdr.DataLength          = len;
    hdr.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
    hdr.BitRateSwitch       = FDCAN_BRS_OFF;
    hdr.FDFormat            = FDCAN_CLASSIC_CAN;
    hdr.TxEventFifoControl  = FDCAN_NO_TX_EVENTS;
    hdr.MessageMarker       = 0;

    HAL_StatusTypeDef st = HAL_FDCAN_AddMessageToTxFifoQ(h, &hdr, (uint8_t *)data);
    if (st == HAL_OK && buffer_index != NULL) {
        *buffer_index = HAL_FDCAN_GetLatestTxFifoQRequestBuffer(h);
    }
    return st;
}

static void can_abort_tx(uint8_t bus)
{
    HAL_FDCAN_AbortTxRequest(can_h(bus), FDCAN_TX_BUFFER0 | FDCAN_TX_BUFFER1 | FDCAN_TX_BUFFER2);
}

static void can_drain(void)
{
    can_frame_t f;
    while (can_bus_pop(&f)) { }
}

/* Wait for a matching frame from can_bus.c's RX queue; other frames are dropped. */
static uint8_t can_wait(uint8_t bus, uint32_t id, const uint8_t *data, uint8_t len, uint32_t timeout_ms)
{
    uint32_t t0 = HAL_GetTick();
    can_frame_t f;
    do {
        while (can_bus_pop(&f)) {
            if (f.bus == bus && f.id == id && !f.extended && f.dlc == len &&
                memcmp(f.data, data, len) == 0) {
                return 1;
            }
        }
    } while ((HAL_GetTick() - t0) < timeout_ms);
    return 0;
}

static void test_can(uint8_t bus)
{
    FDCAN_HandleTypeDef *h = can_h(bus);
    hwt_test_t test = (bus == DDAQ_CAN_BUS_2) ? HWT_TEST_CAN2 : HWT_TEST_CAN1;

    /* Step 1: controller, message RAM, RX interrupt and can_bus.c queue,
     * using internal loopback (nothing leaves the chip). */
    hwt.can_loop_ok[bus] = 0;
    if (can_restart(bus, FDCAN_MODE_INTERNAL_LOOPBACK, ENABLE) == HAL_OK) {
        can_drain();
        for (uint8_t i = 0; i < 4u; i++) {
            uint8_t d[8] = { bus, i, 0x55, 0xAA, 0x0F, 0xF0, 0x00, 0xFF };
            if (can_send(bus, HWT_CAN_ID_SELFTEST, d, 8, NULL) != HAL_OK) break;
            if (!can_wait(bus, HWT_CAN_ID_SELFTEST, d, 8, 20)) break;
            hwt.can_loop_ok[bus]++;
        }
    }

    /* Step 2: TX/RX pins and the transceiver. One attempt in normal mode;
     * the transceiver echoes the bus to RXD, so alone on the bus the only
     * error allowed is "no ACK". */
    uint8_t echo_ok = 0;
    hwt.can_lec[bus] = 0xFFu;
    hwt.can_acked[bus] = 0;
    if (can_restart(bus, FDCAN_MODE_NORMAL, DISABLE) == HAL_OK) {
        FDCAN_ProtocolStatusTypeDef ps;
        HAL_FDCAN_GetProtocolStatus(h, &ps);          /* reading PSR clears LEC */
        uint8_t d[8] = { bus, 0xEC, 0x55, 0xAA, 0x0F, 0xF0, 0x00, 0xFF };
        uint32_t idx = 0;
        if (can_send(bus, HWT_CAN_ID_SELFTEST, d, 8, &idx) == HAL_OK) {
            HAL_Delay(5);                             /* one frame = ~0.25 ms at 500 kbit/s */
            HAL_FDCAN_GetProtocolStatus(h, &ps);
            hwt.can_lec[bus]   = (uint8_t)ps.LastErrorCode;
            hwt.can_acked[bus] = (h->Instance->TXBTO & idx) ? 1u : 0u;
            echo_ok = hwt.can_acked[bus] || (ps.LastErrorCode == FDCAN_PROTOCOL_ERROR_ACK);
        }
    }

    /* Back to the CubeMX settings (normal mode, auto retransmission). */
    if (can_restart(bus, FDCAN_MODE_NORMAL, ENABLE) != HAL_OK) echo_ok = 0;
    can_drain();

    hwt.result[test] = (hwt.can_loop_ok[bus] == 4u && echo_ok) ? HWT_PASS : HWT_FAIL;
}

static void test_can_cross(void)
{
#if HWT_CAN_CROSS_CABLE
    static const uint8_t d1[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    static const uint8_t d2[8] = { 8, 7, 6, 5, 4, 3, 2, 1 };
    can_drain();
    uint8_t ok = (can_send(DDAQ_CAN_BUS_1, HWT_CAN_ID_CROSS_1TO2, d1, 8, NULL) == HAL_OK)
              && can_wait(DDAQ_CAN_BUS_2, HWT_CAN_ID_CROSS_1TO2, d1, 8, 50);
    ok = ok && (can_send(DDAQ_CAN_BUS_2, HWT_CAN_ID_CROSS_2TO1, d2, 8, NULL) == HAL_OK)
            && can_wait(DDAQ_CAN_BUS_1, HWT_CAN_ID_CROSS_2TO1, d2, 8, 50);
    if (!ok) {
        can_abort_tx(DDAQ_CAN_BUS_1);
        can_abort_tx(DDAQ_CAN_BUS_2);
    }
    hwt.result[HWT_TEST_CAN_CROSS] = ok ? HWT_PASS : HWT_FAIL;
#else
    hwt.result[HWT_TEST_CAN_CROSS] = HWT_SKIP;
#endif
}

/* ========================================================================
 * 10-11: SD card (raw driver, then FatFs)
 * ======================================================================== */

#define SD_TEST_FILE      "HWTEST.BIN"
#define SD_REPORT_FILE    "HWTEST.TXT"
#define SD_TEST_BYTES     (256u * 1024u)

static uint32_t sd_buf[4096u / 4u];   /* word-aligned 4 KB */
static FIL      hwt_file;

static void test_sd_card(void)
{
    uint8_t *b = (uint8_t *)sd_buf;

    hwt.sd_cd_pin  = sd_spi_card_detect_raw();
    hwt.sd_present = sd_spi_card_present();

    /* Talk to the card even if PD8 says it is absent, to check the CD polarity. */
    sd_status_t st = sd_spi_init();
    hwt.sd_init_status = (uint8_t)st;
    uint8_t ok = (st == SD_OK);

    if (ok) {
        hwt.sd_sectors = sd_spi_sector_count();
        hwt.sd_mb = hwt.sd_sectors / 2048u;
        if (hwt.sd_sectors == 0u) ok = 0;
        /* Sector 0 holds the MBR or FAT boot sector; both end in 55 AA. Read only. */
        if (sd_spi_read(b, 0, 1) == SD_OK) {
            hwt.sd_sig_ok = (b[510] == 0x55u && b[511] == 0xAAu) ? 1u : 0u;
        }
        if (!hwt.sd_sig_ok) ok = 0;
    }
    hwt.sd_cd_suspect = (st == SD_OK && !hwt.sd_present) ? 1u : 0u;
    hwt.result[HWT_TEST_SD_CARD] = ok ? HWT_PASS : HWT_FAIL;
}

static void fill_pattern(uint32_t first_word)
{
    for (uint32_t i = 0; i < (sizeof sd_buf / 4u); i++) {
        sd_buf[i] = (first_word + i) * 2654435761u + 0x5A5A5A5Au;
    }
}

static uint8_t check_pattern(uint32_t first_word)
{
    for (uint32_t i = 0; i < (sizeof sd_buf / 4u); i++) {
        if (sd_buf[i] != (first_word + i) * 2654435761u + 0x5A5A5A5Au) return 0;
    }
    return 1;
}

static uint32_t kib_per_s(uint32_t bytes, uint32_t ms)
{
    return ms ? (bytes / 1024u) * 1000u / ms : 0u;
}

/* Returns FR_OK with the file closed; hwt.sd_step says how far it got. */
static FRESULT sd_file_test(void)
{
    FRESULT fr;
    UINT n;
    uint32_t t0;

    hwt.sd_step = 2;
    fr = f_open(&hwt_file, SD_TEST_FILE, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
    if (fr != FR_OK) return fr;

    hwt.sd_step = 3;
    t0 = HAL_GetTick();
    for (uint32_t pos = 0; pos < SD_TEST_BYTES; pos += sizeof sd_buf) {
        fill_pattern(pos / 4u);
        fr = f_write(&hwt_file, sd_buf, sizeof sd_buf, &n);
        if (fr == FR_OK && n != sizeof sd_buf) fr = FR_DENIED;   /* card full */
        if (fr != FR_OK) { f_close(&hwt_file); return fr; }
    }
    fr = f_sync(&hwt_file);
    if (fr != FR_OK) { f_close(&hwt_file); return fr; }
    hwt.sd_write_kbps = kib_per_s(SD_TEST_BYTES, HAL_GetTick() - t0);

    hwt.sd_step = 4;
    fr = f_lseek(&hwt_file, 0);
    t0 = HAL_GetTick();
    for (uint32_t pos = 0; fr == FR_OK && pos < SD_TEST_BYTES; pos += sizeof sd_buf) {
        fr = f_read(&hwt_file, sd_buf, sizeof sd_buf, &n);
        if (fr == FR_OK && n != sizeof sd_buf) fr = FR_INT_ERR;
        if (fr == FR_OK && !check_pattern(pos / 4u)) {
            hwt.sd_step = 5;
            fr = FR_INT_ERR;
        }
    }
    hwt.sd_read_kbps = kib_per_s(SD_TEST_BYTES, HAL_GetTick() - t0);
    f_close(&hwt_file);
    if (fr != FR_OK) return fr;

    f_unlink(SD_TEST_FILE);
    return FR_OK;
}

/* Returns 1 with the volume still mounted (for the report) when it passed. */
static uint8_t test_sd_fatfs(void)
{
    hwt.sd_step = 1;
    FRESULT fr = f_mount(&USERFatFs, USERPath, 1);
    if (fr == FR_OK) fr = sd_file_test();

    hwt.sd_fresult = (uint8_t)fr;
    if (fr != FR_OK) {
        f_mount(NULL, USERPath, 0);
        hwt.result[HWT_TEST_SD_FATFS] = HWT_FAIL;
        return 0;
    }
    hwt.sd_step = 0;
    hwt.result[HWT_TEST_SD_FATFS] = HWT_PASS;
    return 1;
}

/* ========================================================================
 * 12: USB (no device stack: count what the host sends)
 * ======================================================================== */

static uint8_t  usb_running;
static uint32_t usb_start_ms;
static uint8_t  usb_judged;

static void usb_start(void)
{
    /* Packet memory for EP0 OUT/IN, as a CubeMX USB device stack sets it up. */
    HAL_PCDEx_PMAConfig(&hpcd_USB_FS, 0x00, PCD_SNG_BUF, 0x18);
    HAL_PCDEx_PMAConfig(&hpcd_USB_FS, 0x80, PCD_SNG_BUF, 0x58);
    __HAL_RCC_CRS_CLEAR_FLAG(RCC_CRS_FLAG_SYNCOK | RCC_CRS_FLAG_SYNCWARN);
    HAL_PCD_Start(&hpcd_USB_FS);            /* connects the D+ pull-up */
    usb_running  = 1;
    usb_judged   = 0;
    usb_start_ms = HAL_GetTick();
}

static void usb_stop(void)
{
    HAL_PCD_Stop(&hpcd_USB_FS);
    usb_running = 0;
}

/* USB interrupt is not enabled in CubeMX, so the PCD handler is polled. */
static void usb_poll(uint32_t now)
{
    uint8_t vbus = (HAL_GPIO_ReadPin(VBUS_SENSE_GPIO_Port, VBUS_SENSE_Pin) == GPIO_PIN_SET);

    if (!usb_running) {
        if (vbus) usb_start();
        return;
    }
    if (!vbus) {                            /* cable pulled: re-test on the next plug-in */
        usb_stop();
        return;
    }

    HAL_PCD_IRQHandler(&hpcd_USB_FS);
    if (__HAL_RCC_CRS_GET_FLAG(RCC_CRS_FLAG_SYNCOK) || __HAL_RCC_CRS_GET_FLAG(RCC_CRS_FLAG_SYNCWARN)) {
        hwt.usb_sof_seen = 1;
    }

    if (!usb_judged) {
        uint8_t pass = (hwt.usb_resets > 0u && hwt.usb_setups > 0u && hwt.usb_sof_seen);
        if (pass || (now - usb_start_ms) >= 5000u) {
            hwt.result[HWT_TEST_USB] = pass ? HWT_PASS : HWT_FAIL;
            usb_judged = 1;
            summarise();
        }
    }
}

/* HAL callbacks (weak in stm32g4xx_hal_pcd.c) */
void HAL_PCD_ResetCallback(PCD_HandleTypeDef *hpcd)
{
    hwt.usb_resets++;
    HAL_PCD_EP_Open(hpcd, 0x00, 64, EP_TYPE_CTRL);
    HAL_PCD_EP_Open(hpcd, 0x80, 64, EP_TYPE_CTRL);
}

void HAL_PCD_SetupStageCallback(PCD_HandleTypeDef *hpcd)
{
    hwt.usb_setups++;
    memcpy(hwt.usb_last_setup, hpcd->Setup, sizeof hwt.usb_last_setup);
    /* No stack to answer with: stall so the host gives up quickly. */
    HAL_PCD_EP_SetStall(hpcd, 0x80);
    HAL_PCD_EP_SetStall(hpcd, 0x00);
}

/* ========================================================================
 * Live readings
 * ======================================================================== */

static void sample_live(void)
{
    hwt.node_id = node_id_read();
    hwt.node_id_pins =
        (uint8_t)((HAL_GPIO_ReadPin(NODE_ID0_GPIO_Port, NODE_ID0_Pin) == GPIO_PIN_SET ? 1u : 0u) |
                  (HAL_GPIO_ReadPin(NODE_ID1_GPIO_Port, NODE_ID1_Pin) == GPIO_PIN_SET ? 2u : 0u));

    uint8_t cd = sd_spi_card_detect_raw();
    if (cd != hwt.sd_cd_pin) hwt.sd_cd_changes++;
    hwt.sd_cd_pin = cd;
    hwt.vbus_pin = (HAL_GPIO_ReadPin(VBUS_SENSE_GPIO_Port, VBUS_SENSE_Pin) == GPIO_PIN_SET) ? 1u : 0u;

    uint16_t ai[DDAQ_NUM_AI];
    if (ads8688_read_all(ai) == ADS8688_OK) {
        for (uint8_t ch = 0; ch < DDAQ_NUM_AI; ch++) {
            hwt.ai_raw[ch] = ai[ch];
            hwt.ai_mv[ch]  = (int32_t)(sensors_ai_volts(ch, ai[ch]) * 1000.0f);
            hwt.ai_eng[ch] = sensors_ai_value(ch, ai[ch]);
        }
    } else {
        hwt.ai_errors++;
    }

    if (adc_average(&hadc2, &hwt.aux_raw[0])) hwt.aux_mv[0] = aux_raw_to_mv(hwt.aux_raw[0]);
    if (adc_average(&hadc3, &hwt.aux_raw[1])) hwt.aux_mv[1] = aux_raw_to_mv(hwt.aux_raw[1]);

    for (uint8_t ch = 0; ch < DDAQ_NUM_FREQ; ch++) {
        hwt.freq_period[ch] = freq_in_get_period_ticks(ch);
        hwt.freq_hz[ch]     = freq_in_get_hz(ch);
    }

    for (uint8_t bus = 0; bus < 2u; bus++) {
        FDCAN_HandleTypeDef *h = can_h(bus);
        FDCAN_ErrorCountersTypeDef ec;
        FDCAN_ProtocolStatusTypeDef ps;
        if (HAL_FDCAN_GetErrorCounters(h, &ec) == HAL_OK) {
            hwt.can_tec[bus] = (uint8_t)ec.TxErrorCnt;
            hwt.can_rec[bus] = (uint8_t)ec.RxErrorCnt;
        }
        if (HAL_FDCAN_GetProtocolStatus(h, &ps) == HAL_OK && ps.BusOff) {
            hwt.can_bus_off[bus]++;
            CLEAR_BIT(h->Instance->CCCR, FDCAN_CCCR_INIT);   /* start bus-off recovery */
        }
    }
}

/* ========================================================================
 * Live CAN: ping/pong and status frames
 * ======================================================================== */

static void can_send_live(uint8_t bus, uint32_t id, const uint8_t *data, uint8_t len)
{
    /* With nobody to ACK, frames retry forever and fill the FIFO. Drop the
     * stale ones so fresh data goes out as soon as an adapter is plugged in. */
    if (HAL_FDCAN_GetTxFifoFreeLevel(can_h(bus)) == 0u) {
        can_abort_tx(bus);
        hwt.can_tx_dropped[bus]++;
        return;
    }
    if (can_bus_send(bus, id, data, len) == HAL_OK) hwt.can_tx_queued[bus]++;
    else                                            hwt.can_tx_dropped[bus]++;
}

static void build_status_frame(uint8_t slot, uint8_t d[8])
{
    memset(d, 0, 8);
    switch (slot) {
    case 0: {
        uint32_t pass = 0, fail = 0;
        for (uint8_t i = 0; i < HWT_TEST_COUNT; i++) {
            if (hwt.result[i] == HWT_PASS) pass |= 1u << i;
            if (hwt.result[i] == HWT_FAIL) fail |= 1u << i;
        }
        put_u16(&d[0], pass);
        put_u16(&d[2], fail);
        d[4] = hwt.node_id;
        d[5] = (uint8_t)((hwt.sd_cd_pin ? 0x01u : 0u) | (hwt.sd_present ? 0x02u : 0u) |
                         (hwt.vbus_pin ? 0x04u : 0u) | (uint8_t)(hwt.node_id_pins << 3));
        put_u16(&d[6], HAL_GetTick() / 1000u);
        break;
    }
    case 1:
    case 2:
        for (uint8_t i = 0; i < 4u; i++) put_u16(&d[2u * i], hwt.ai_raw[(slot - 1u) * 4u + i]);
        break;
    case 3:
        put_u16(&d[0], hwt.aux_mv[0] > 0 ? (uint32_t)hwt.aux_mv[0] : 0u);
        put_u16(&d[2], hwt.aux_mv[1] > 0 ? (uint32_t)hwt.aux_mv[1] : 0u);
        put_u16(&d[4], hwt.vdda_mv);
        put_u16(&d[6], hwt.loops & 0xFFFFu);
        break;
    default:
        for (uint8_t i = 0; i < 4u; i++) put_u16(&d[2u * i], (uint32_t)(hwt.freq_hz[i] * 10.0f));
        break;
    }
}

static void can_service(uint32_t now)
{
    can_frame_t f;
    while (can_bus_pop(&f)) {
        uint8_t b = (f.bus == DDAQ_CAN_BUS_2) ? 1u : 0u;
        hwt.can_rx[b]++;
        hwt.can_last_rx_id[b] = f.id;
        if (!f.extended && f.id == HWT_CAN_ID_PING) {
            can_send_live(f.bus, HWT_CAN_ID_PONG, f.data, f.dlc);
        }
    }

    /* One status frame every 20 ms, so the 3-deep TX FIFO never overflows
     * while someone is ACKing; each frame repeats every 100 ms. */
    static uint32_t last_ms;
    static uint8_t  slot;
    if ((now - last_ms) >= 20u) {
        last_ms = now;
        uint8_t d[8];
        build_status_frame(slot, d);
        can_send_live(DDAQ_CAN_BUS_1, HWT_CAN_ID_STATUS + slot, d, 8);
        can_send_live(DDAQ_CAN_BUS_2, HWT_CAN_ID_STATUS + slot, d, 8);
        slot = (uint8_t)((slot + 1u) % 5u);
    }
}

/* ========================================================================
 * LEDs
 * ======================================================================== */

static void led_service(uint32_t now)
{
    leds_set(LED_STAT, (now % 1000u) < 100u);          /* heartbeat */

    if (hwt.first_fail == 0u) {
        leds_set(LED_FAULT, 0);
    } else {                                            /* N blinks, then a pause */
        uint32_t blinks = hwt.first_fail * 500u;
        uint32_t t = now % (blinks + 1500u);
        leds_set(LED_FAULT, (t < blinks) && ((t % 500u) < 250u));
    }

    static uint32_t last_rx, flash_until;
    uint32_t rx = hwt.can_rx[0] + hwt.can_rx[1];
    if (rx != last_rx) {
        last_rx = rx;
        flash_until = now + 20u;
    }
    leds_set(LED_CAN, (int32_t)(flash_until - now) > 0);
}

/* ========================================================================
 * Report file
 * ======================================================================== */

static FRESULT write_report(void)
{
    FIL *f = &hwt_file;
    FRESULT fr = f_open(f, SD_REPORT_FILE, FA_CREATE_ALWAYS | FA_WRITE);
    if (fr != FR_OK) return fr;

    f_printf(f, "DDAQ hardware test, firmware %u.%u, built " __DATE__ " " __TIME__ "\r\n",
             (unsigned)DDAQ_FW_VERSION_MAJOR, (unsigned)DDAQ_FW_VERSION_MINOR);
    f_printf(f, "%u test(s) failed, first failure #%u\r\n\r\n",
             (unsigned)hwt.fail_count, (unsigned)hwt.first_fail);
    for (uint8_t i = 0; i < HWT_TEST_COUNT; i++) {
        f_printf(f, "%2u  %-10s %s\r\n", (unsigned)(i + 1u), test_name[i], result_name[hwt.result[i]]);
    }

    f_printf(f, "\r\nClock     SYSCLK %u Hz, TIM6 %u Hz, TIM2 %u Hz\r\n",
             (unsigned)hwt.sysclk_hz, (unsigned)hwt.tim6_hz, (unsigned)hwt.tim2_hz);
    f_printf(f, "ADS8688   init status %u, read_all %u us. Registers read/expected:",
             (unsigned)hwt.ads_init_status, (unsigned)hwt.ads_read_us);
    for (uint8_t i = 0; i < 10u; i++) {
        f_printf(f, " %02X/%02X", (unsigned)hwt.ads_reg[i], (unsigned)hwt.ads_reg_expected[i]);
    }
    f_printf(f, "\r\nMCU ADC   AI8+AI9 conversion %u us, VDDA %u mV (VREFINT raw %u)\r\n",
             (unsigned)hwt.aux_read_us, (unsigned)hwt.vdda_mv, (unsigned)hwt.vrefint_raw);
    for (uint8_t b = 0; b < 2u; b++) {
        f_printf(f, "CAN%u      loopback %u/4, echo LEC %u, ACKed by another node %u\r\n",
                 (unsigned)(b + 1u), (unsigned)hwt.can_loop_ok[b], (unsigned)hwt.can_lec[b],
                 (unsigned)hwt.can_acked[b]);
    }
    f_printf(f, "          LEC: 0 none, 3 no ACK (normal when alone), 4/5 bit error, 7 no activity\r\n");
    f_printf(f, "SD        init %u, %u MB, sector-0 signature %u, CD pin %u, card present %u%s\r\n",
             (unsigned)hwt.sd_init_status, (unsigned)hwt.sd_mb, (unsigned)hwt.sd_sig_ok,
             (unsigned)hwt.sd_cd_pin, (unsigned)hwt.sd_present,
             hwt.sd_cd_suspect ? "  <- CD polarity wrong? see SD_CD_CARD_IN_LEVEL" : "");
    f_printf(f, "          write %u KiB/s, read %u KiB/s\r\n",
             (unsigned)hwt.sd_write_kbps, (unsigned)hwt.sd_read_kbps);
    f_printf(f, "USB       VBUS %u, resets %u, SETUPs %u, SOF %u\r\n",
             (unsigned)hwt.vbus_pin, (unsigned)hwt.usb_resets, (unsigned)hwt.usb_setups,
             (unsigned)hwt.usb_sof_seen);

    f_printf(f, "\r\nInputs at power-up\r\n");
    f_printf(f, "Node ID   %u (pins %u)\r\n", (unsigned)hwt.node_id, (unsigned)hwt.node_id_pins);
    for (uint8_t ch = 0; ch < DDAQ_NUM_AI; ch++) {
        f_printf(f, "AI%u       raw %5u  %5d mV  (%s)\r\n", (unsigned)ch, (unsigned)hwt.ai_raw[ch],
                 (int)hwt.ai_mv[ch], sensor_cfg[ch].name);
    }
    for (uint8_t ch = 0; ch < DDAQ_NUM_AUX; ch++) {
        f_printf(f, "AI%u       raw %5u  %5d mV\r\n", (unsigned)(ch + 8u), (unsigned)hwt.aux_raw[ch],
                 (int)hwt.aux_mv[ch]);
    }
    for (uint8_t ch = 0; ch < DDAQ_NUM_FREQ; ch++) {
        f_printf(f, "FREQ%u     period %u ticks (0.1 us)\r\n", (unsigned)(ch + 1u),
                 (unsigned)hwt.freq_period[ch]);
    }

    fr = f_close(f);
    return fr;
}

/* ========================================================================
 * Entry points
 * ======================================================================== */

void hw_test_init(void)
{
    memset(&hwt, 0, sizeof hwt);
    dwt_init();

    led_walk();
    leds_set(LED_STAT, 1);                 /* steady on = tests running */

    test_clock();
    test_tim6();
    freq_in_start();
    test_tim2();
    test_ads8688();
    test_aux_adc();
    test_can(DDAQ_CAN_BUS_1);
    test_can(DDAQ_CAN_BUS_2);
    test_can_cross();
    test_sd_card();
    uint8_t mounted = test_sd_fatfs();

    /* USB: with a cable in, give the host up to 5 s to enumerate. */
    if (HAL_GPIO_ReadPin(VBUS_SENSE_GPIO_Port, VBUS_SENSE_Pin) == GPIO_PIN_SET) {
        usb_start();
        uint32_t t0 = HAL_GetTick();
        while (!usb_judged && (HAL_GetTick() - t0) < 5500u) usb_poll(HAL_GetTick());
        if (!usb_judged) hwt.result[HWT_TEST_USB] = HWT_SKIP;   /* cable pulled meanwhile */
    } else {
        hwt.result[HWT_TEST_USB] = HWT_SKIP;
    }

    sample_live();
    summarise();

    if (mounted) {
        FRESULT fr = write_report();
        if (fr != FR_OK) {
            hwt.result[HWT_TEST_SD_FATFS] = HWT_FAIL;
            hwt.sd_step = 6;
            hwt.sd_fresult = (uint8_t)fr;
            summarise();
        }
        f_mount(NULL, USERPath, 0);
    }

    hwt.done = 1;
    leds_set(LED_STAT, 0);
}

void hw_test_loop(void)
{
    static uint32_t last_ms;
    uint32_t now = HAL_GetTick();

    hwt.sd_present = sd_spi_card_present();   /* call often so the debounce works */

    if ((now - last_ms) >= 100u) {
        last_ms = now;
        sample_live();
        hwt.loops++;
    }
    usb_poll(now);
    can_service(now);
    led_service(now);
}

#endif /* DDAQ_HW_TEST */
