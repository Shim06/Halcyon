/*
 * wav.c
 *
 *  Created on: Sep 1, 2026
 *      Author: Shim Manaloto
 */

#include <string.h>
#include <stdio.h>
#include "wav.h"

extern DMA_HandleTypeDef hdma_sdio;

#define AUDIO_HALF_BUF_SIZE (7680)
#define AUDIO_BUF_SIZE (AUDIO_HALF_BUF_SIZE * 2)
static int32_t audio_buf[AUDIO_BUF_SIZE] __attribute__((aligned(32)));

static FIL fil;
static wav_header_t header;
static SAI_HandleTypeDef* audio_hsai = NULL;

static uint8_t audio_active = 0;
static uint8_t audio_paused = 0;

static uint32_t bytes_remaining;
static volatile uint8_t refill_half = 0;
static volatile uint8_t refill_full = 0;
static volatile uint8_t playback_finished = 0;
static volatile uint8_t playback_error = 0;

#define VOLUME_PERCENT 8

static void refill_buffer(int32_t *buffer);

static HAL_StatusTypeDef set_sample_rate(SAI_HandleTypeDef *hsai, uint32_t fs)
{
    int f441 = (fs % 11025) == 0;
    if (!f441 && (fs % 8000) != 0) return HAL_ERROR;
    if (fs > 192000) return HAL_ERROR;

    RCC_PeriphCLKInitTypeDef c =
    { 0 };
    c.PeriphClockSelection = RCC_PERIPHCLK_SAI1;
    c.Sai1ClockSelection = RCC_SAI1CLKSOURCE_PLL2;
    c.PLL2.PLL2Source = RCC_PLLSOURCE_HSE;
    c.PLL2.PLL2M = 5;
    c.PLL2.PLL2N = f441 ? 94 : 108;
    c.PLL2.PLL2FRACN = f441 ? 6821 : 1101;
    c.PLL2.PLL2P = f441 ? 42 : 44;
    c.PLL2.PLL2Q = 5;
    c.PLL2.PLL2R = 5;
    c.PLL2.PLL2RGE = RCC_PLLVCIRANGE_0;
    c.PLL2.PLL2ClockOut = RCC_PLL2_DIVP;
    if (HAL_RCCEx_PeriphCLKConfig(&c) != HAL_OK) return HAL_ERROR;

    hsai->Init.AudioFrequency = fs;
    return HAL_SAI_Init(hsai);
}

FRESULT audio_play(const char *path, SAI_HandleTypeDef *hsai)
{
    FRESULT fr;
    HAL_StatusTypeDef status;
    audio_hsai = hsai;
    refill_half = 0;
    refill_full = 0;
    playback_finished = 0;
    playback_error = 0;
    audio_paused = 0;

    if (audio_active) audio_stop();

    fr = f_open(&fil, path, FA_READ);
    if (fr != FR_OK)
    {
        printf("f_open failed: (%i)\r\n", fr);
        return fr;
    }

    fr = WAV_parse_header(&fil, &header);
    if (fr != FR_OK)
    {
        f_close(&fil);
        return fr;
    }

    printf("WAV: %lu Hz, %u ch, %u bit, blockAlign=%u, dataSize=%lu bytes\r\n",
            header.sample_rate, header.num_channels, header.bits_per_sample,
            header.block_align, header.data_size);

    uint16_t bits = header.bits_per_sample;
    if ((bits != 16 && bits != 24 && bits != 32) || header.num_channels != 2
            || set_sample_rate(hsai, header.sample_rate) != HAL_OK)
    {
        f_close(&fil);
        return FR_INT_ERR;
    }

    fr = f_lseek(&fil, header.data_offset);
    if (fr != FR_OK)
    {
        f_close(&fil);
        return fr;
    }

    bytes_remaining = header.data_size;

    memset(audio_buf, 0, sizeof(audio_buf));
    refill_buffer(&audio_buf[0]);
    refill_buffer(&audio_buf[AUDIO_HALF_BUF_SIZE]);

    status = HAL_SAI_Transmit_DMA(hsai, (uint8_t*) audio_buf, AUDIO_BUF_SIZE);
    if (status != HAL_OK)
    {
        printf("HAL_SAI_Transmit_DMA failed: %d\r\n", status);
        f_close(&fil);
        return FR_INT_ERR;
    }

    audio_active = 1;
    printf("DMA playback started\r\n");

    return FR_OK;
}

FRESULT audio_pause(void)
{
    if (!audio_active) return FR_INVALID_OBJECT;
    if (audio_paused) return FR_OK;
    if (HAL_SAI_DMAPause(audio_hsai) != HAL_OK) return FR_INT_ERR;
    audio_paused = 1;

    return FR_OK;
}

FRESULT audio_resume(void)
{
    if (!audio_active) return FR_INVALID_OBJECT;
    if (!audio_paused) return FR_OK;
    if (HAL_SAI_DMAResume(audio_hsai) != HAL_OK) return FR_INT_ERR;
    audio_paused = 0;

    return FR_OK;
}

FRESULT audio_stop(void)
{
    FRESULT fr;
    if (!audio_active) return FR_OK;
    if (HAL_SAI_DMAStop(audio_hsai) != HAL_OK) return FR_INT_ERR;
    fr = f_close(&fil);
    audio_active = 0;
    audio_paused = 0;

    return fr;
}

void audio_process()
{
    if (refill_half)
    {
        refill_half = 0;
        refill_buffer(&audio_buf[0]);
    }

    else if (refill_full)
    {
        refill_full = 0;
        refill_buffer(&audio_buf[AUDIO_HALF_BUF_SIZE]);
    }

    if (bytes_remaining == 0)
    {
        if (refill_half && refill_full)
        {
            HAL_SAI_DMAStop(audio_hsai);
            f_close(&fil);
            playback_finished = 1;
        }
    }

}

static void refill_buffer(int32_t *buffer)
{
    FRESULT fr;
    UINT br;

    if (bytes_remaining == 0)
    {
        printf("EOF: zero filling buffer\r\n");
        memset(buffer, 0, AUDIO_HALF_BUF_SIZE * sizeof(int32_t));
        return;
    }

    UINT bps = header.bits_per_sample / 8; // 2, 3, 4
    UINT want = AUDIO_HALF_BUF_SIZE * bps;
    if (want > bytes_remaining) want = bytes_remaining;

    // read into the tail, expand forward in place
    uint8_t* src = (uint8_t*) buffer + AUDIO_HALF_BUF_SIZE * (4 - bps);
    fr = f_read(&fil, src, want, &br);
    if (fr != FR_OK || br < want)
    {
        printf("read: fr=%d br=%u want=%u left=%lu\r\n", fr, br, want,
                bytes_remaining);
    }
    if (fr != FR_OK)
    {
        playback_error = 1;
        br = 0;
    }
    bytes_remaining = (br < want || fr != FR_OK) ? 0 : bytes_remaining - br;

#define VOLUME_Q31 (((int64_t)VOLUME_PERCENT << 31) / 100)
    UINT n = br / bps;
    for (UINT i = 0; i < n; i++, src += bps)
    {
        uint32_t v = 0;
        for (UINT b = 0; b < bps; b++)
            v |= (uint32_t) src[b] << (8 * (4 - bps + b));
        buffer[i] = (int32_t) (((int32_t) v * VOLUME_Q31) >> 31);
    }
    memset(&buffer[n], 0, (AUDIO_HALF_BUF_SIZE - n) * sizeof(int32_t));
}

FRESULT WAV_parse_header(FIL *fil, wav_header_t *header)
{
    uint8_t chunk_id[4];
    uint32_t chunk_size;
    UINT br;
    FRESULT fr;
    uint8_t has_fmt = 0;
    uint8_t has_data = 0;

    // Parse riff header
    uint8_t riff_header[12];
    fr = f_read(fil, riff_header, 12, &br);
    if (fr != FR_OK || br != 12) return FR_INT_ERR;

    if (memcmp(&riff_header[0], "RIFF", 4) != 0
            || memcmp(&riff_header[8], "WAVE", 4) != 0)
    {
        printf("Not a valid WAV file\r\n");
        return FR_INT_ERR;
    }

    // Walk the header chunks
    while (1)
    {
        fr = f_read(fil, chunk_id, 4, &br);
        if (fr != FR_OK || br != 4) break;

        fr = f_read(fil, &chunk_size, 4, &br);
        if (fr != FR_OK || br != 4) return FR_INT_ERR;

        if (memcmp(chunk_id, "fmt ", 4) == 0)
        {
            static const int fmt_chunk_size = 16;
            uint8_t fmt_buf[fmt_chunk_size];
            if (chunk_size < fmt_chunk_size) return FR_INT_ERR;

            fr = f_read(fil, fmt_buf, 16, &br);
            if (fr != FR_OK || br != 16) return FR_INT_ERR;

            uint16_t audio_format = fmt_buf[0] | (fmt_buf[1] << 8);
            header->num_channels = fmt_buf[2] | (fmt_buf[3] << 8);
            header->sample_rate = fmt_buf[4] | (fmt_buf[5] << 8)
                    | (fmt_buf[6] << 16) | (fmt_buf[7] << 24);
            header->block_align = fmt_buf[12] | (fmt_buf[13] << 8);
            header->bits_per_sample = fmt_buf[14] | (fmt_buf[15] << 8);

            if (audio_format != 1 && audio_format != 0xFFFE)
            {
                printf("Unsupported WAV format tag: %u\r\n", audio_format);
                return FR_INT_ERR;
            }

            if (chunk_size > 16) f_lseek(fil, f_tell(fil) + (chunk_size - 16));
            has_fmt = 1;
        }
        else if (memcmp(chunk_id, "data", 4) == 0)
        {
            header->data_offset = f_tell(fil);
            header->data_size = chunk_size;
            has_data = 1;
        }
        else f_lseek(fil, f_tell(fil) + chunk_size);

        if (memcmp(chunk_id, "data", 4) != 0 && (chunk_size & 1))
            f_lseek(fil, f_tell(fil) + 1);

        if (has_fmt && has_data) break;
    }

    return FR_OK;
}

void HAL_SAI_TxHalfCpltCallback(SAI_HandleTypeDef *hsai)
{
    refill_half = 1;
}

void HAL_SAI_TxCpltCallback(SAI_HandleTypeDef *hsai)
{
    refill_full = 1;
}
