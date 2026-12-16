#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "stm32u5xx_hal.h"

extern SPI_HandleTypeDef hspi2;
#define SD_SPI      (&hspi2)
#define CS_PORT     GPIOB
#define CS_PIN      GPIO_PIN_12
#define PRESC_SLOW  SPI_BAUDRATEPRESCALER_256
#define PRESC_FAST  SPI_BAUDRATEPRESCALER_4

#define CMD0   0
#define CMD8   8
#define CMD9   9
#define CMD12  12
#define CMD16  16
#define CMD17  17
#define CMD18  18
#define CMD24  24
#define CMD25  25
#define CMD55  55
#define CMD58  58
#define ACMD23 (0x80 + 23)
#define ACMD41 (0x80 + 41)

#define CT_SD1   1
#define CT_SD2   2
#define CT_BLOCK 4

static volatile DSTATUS Stat = STA_NOINIT;
static BYTE CardType;

/* All 0xFF. Used as the dummy transmit data whenever we only want to clock bytes in. */
static BYTE ffbuf[512];

static volatile uint8_t dma_state; /* 0 busy, 1 done, 2 error */

void HAL_SPI_TxRxCpltCallback(SPI_HandleTypeDef *h)
{
    if (h == SD_SPI) dma_state = 1;
}
void HAL_SPI_TxCpltCallback(SPI_HandleTypeDef *h)
{
    if (h == SD_SPI) dma_state = 1;
}
void HAL_SPI_ErrorCallback(SPI_HandleTypeDef *h)
{
    if (h == SD_SPI) dma_state = 2;
}

static int dma_wait(void)
{
    uint32_t t = HAL_GetTick();
    while (dma_state == 0)
    {
        if (HAL_GetTick() - t > 100)
        {
            HAL_SPI_Abort(SD_SPI);
            return 0;
        }
        __WFI();
    }
    return dma_state == 1;
}

static int wait_ready(uint32_t timeout_ms)
{
    uint32_t start = HAL_GetTick();
    BYTE rx;

    do
    {
        rx = 0;
        HAL_SPI_TransmitReceive(SD_SPI, ffbuf, &rx, 1, 100);
        if (rx == 0xFF) return 1;
    }
    while (HAL_GetTick() - start < timeout_ms);

    return 0;
}

static void deselect(void)
{
    HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_SET);
    HAL_SPI_Transmit(SD_SPI, ffbuf, 1, 100); /* release DO */
}

static int select_card(void)
{
    HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_RESET);
    HAL_SPI_Transmit(SD_SPI, ffbuf, 1, 100);

    if (wait_ready(500)) return 1;

    deselect();
    return 0;
}

static int receive_block(BYTE *buff, UINT len)
{
    uint32_t start = HAL_GetTick();
    BYTE token;

    /* wait for the data start token */
    do
    {
        token = 0xFF;
        HAL_SPI_TransmitReceive(SD_SPI, ffbuf, &token, 1, 100);
    }
    while (token == 0xFF && HAL_GetTick() - start < 200);
    if (token != 0xFE) return 0;

    if (len >= 512) /* data blocks use DMA; the 16-byte CSD stays polled */
    {
        dma_state = 0;
        if (HAL_SPI_TransmitReceive_DMA(SD_SPI, ffbuf, buff, len) != HAL_OK)
            return 0;
        if (!dma_wait()) return 0;
    }
    else if (HAL_SPI_TransmitReceive(SD_SPI, ffbuf, buff, len, 1000) != HAL_OK)
        return 0;

    HAL_SPI_Transmit(SD_SPI, ffbuf, 2, 100); /* discard CRC */
    return 1;
}

static int transmit_block(const BYTE *buff, BYTE token)
{
    BYTE response;

    if (!wait_ready(500)) return 0;
    if (HAL_SPI_Transmit(SD_SPI, &token, 1, 100) != HAL_OK) return 0;

    if (token != 0xFD)
    { /* 0xFD = stop token, no data */
        dma_state = 0;
        if (HAL_SPI_Transmit_DMA(SD_SPI, (BYTE*) buff, 512) != HAL_OK) return 0;
        if (!dma_wait()) return 0;

        HAL_SPI_Transmit(SD_SPI, ffbuf, 2, 100); /* dummy CRC */

        response = 0;
        if (HAL_SPI_TransmitReceive(SD_SPI, ffbuf, &response, 1, 100) != HAL_OK)
            return 0;
        if ((response & 0x1F) != 0x05) return 0;
    }
    return 1;
}

static BYTE send_cmd(BYTE cmd, DWORD arg)
{
    BYTE n, res, packet[6];

    if (cmd & 0x80)
    { /* ACMD: send CMD55 first */
        cmd &= 0x7F;
        res = send_cmd(CMD55, 0);
        if (res > 1) return res;
    }

    if (cmd != CMD12)
    {
        deselect();
        if (!select_card()) return 0xFF;
    }

    packet[0] = 0x40 | cmd;
    packet[1] = (BYTE) (arg >> 24);
    packet[2] = (BYTE) (arg >> 16);
    packet[3] = (BYTE) (arg >> 8);
    packet[4] = (BYTE) arg;

    if (cmd == CMD0) packet[5] = 0x95;
    else if (cmd == CMD8) packet[5] = 0x87;
    else packet[5] = 0x01;

    HAL_SPI_Transmit(SD_SPI, packet, 6, 100);

    if (cmd == CMD12) HAL_SPI_Transmit(SD_SPI, ffbuf, 1, 100); /* skip stuff byte */

    n = 10;
    do
    {
        res = 0xFF;
        HAL_SPI_TransmitReceive(SD_SPI, ffbuf, &res, 1, 100);
    }
    while ((res & 0x80) && --n);

    return res;
}

static int acmd41_wait(DWORD arg)
{
    uint32_t start = HAL_GetTick();

    do
    {
        if (send_cmd(ACMD41, arg) == 0) return 1;
    }
    while (HAL_GetTick() - start < 1000);

    return 0;
}

DSTATUS disk_status(BYTE pdrv)
{
    if (pdrv) return STA_NOINIT;
    return Stat;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    BYTE ty = 0;
    BYTE ocr[4];
    int attempt;
    int card_idle = 0;

    if (pdrv) return STA_NOINIT;

    memset(ffbuf, 0xFF, sizeof ffbuf);

    /* Slow clock for card identification: change only the MBR bits in CFG1 (SPE must be 0;
     the HAL leaves the SPI disabled between blocking transfers) */
    __HAL_SPI_DISABLE(SD_SPI);
    MODIFY_REG(SD_SPI->Instance->CFG1, SPI_CFG1_MBR, PRESC_SLOW);
    SD_SPI->Init.BaudRatePrescaler = PRESC_SLOW;

    HAL_GPIO_WritePin(CS_PORT, CS_PIN, GPIO_PIN_SET);
    HAL_SPI_Transmit(SD_SPI, ffbuf, 10, 100); /* 80 dummy clocks */

    /* Some cards need several CMD0 attempts after power-up */
    for (attempt = 0; attempt < 5; attempt++)
    {
        if (send_cmd(CMD0, 0) == 1)
        {
            card_idle = 1;
            break;
        }
        deselect();
        HAL_SPI_Transmit(SD_SPI, ffbuf, 10, 100); /* extra dummy clocks */
        HAL_Delay(10);
    }

    if (card_idle)
    {
        if (send_cmd(CMD8, 0x1AA) == 1)
        { /* SDv2 */
            HAL_SPI_TransmitReceive(SD_SPI, ffbuf, ocr, 4, 100);

            if (ocr[2] == 0x01 && ocr[3] == 0xAA && acmd41_wait(1UL << 30)
                    && send_cmd(CMD58, 0) == 0)
            {
                HAL_SPI_TransmitReceive(SD_SPI, ffbuf, ocr, 4, 100);

                if (ocr[0] & 0x40) ty = CT_SD2 | CT_BLOCK;
                else ty = CT_SD2;
            }
        }
        else
        { /* SDv1 */
            if (send_cmd(ACMD41, 0) <= 1 && acmd41_wait(0)
                    && send_cmd(CMD16, 512) == 0) ty = CT_SD1;
        }
    }

    CardType = ty;
    deselect();

    if (ty)
    {
        /* Full speed: change only the MBR bits in CFG1 (SPE must be 0;
         the HAL leaves the SPI disabled between blocking transfers) */
        __HAL_SPI_DISABLE(SD_SPI);
        MODIFY_REG(SD_SPI->Instance->CFG1, SPI_CFG1_MBR, PRESC_FAST);
        SD_SPI->Init.BaudRatePrescaler = PRESC_FAST;
        Stat &= ~STA_NOINIT;
    }
    else Stat = STA_NOINIT;

    return Stat;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;
    if (!(CardType & CT_BLOCK)) sector *= 512;

    if (count == 1)
    {
        if (send_cmd(CMD17, sector) == 0 && receive_block(buff, 512)) count = 0;
    }
    else if (send_cmd(CMD18, sector) == 0)
    {
        do
        {
            if (!receive_block(buff, 512)) break;
            buff += 512;
        }
        while (--count);

        send_cmd(CMD12, 0);
    }

    deselect();
    return count ? RES_ERROR : RES_OK;
}

#if FF_FS_READONLY == 0
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    if (pdrv || !count) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;
    if (!(CardType & CT_BLOCK)) sector *= 512;

    if (count == 1)
    {
        if (send_cmd(CMD24, sector) == 0 && transmit_block(buff, 0xFE)) count =
                0;
    }
    else
    {
        send_cmd(ACMD23, count);

        if (send_cmd(CMD25, sector) == 0)
        {
            do
            {
                if (!transmit_block(buff, 0xFC)) break;
                buff += 512;
            }
            while (--count);

            if (!transmit_block(0, 0xFD)) count = 1;
        }
    }

    deselect();
    return count ? RES_ERROR : RES_OK;
}
#endif

#if FF_USE_MKFS || FF_FS_READONLY == 0
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    DRESULT res = RES_ERROR;
    BYTE csd[16];
    BYTE n;
    DWORD cs;

    if (pdrv) return RES_PARERR;
    if (Stat & STA_NOINIT) return RES_NOTRDY;

    switch (cmd)
    {
    case CTRL_SYNC:
        if (select_card()) res = RES_OK;
        break;

    case GET_SECTOR_COUNT:
        if (send_cmd(CMD9, 0) == 0 && receive_block(csd, 16))
        {
            if ((csd[0] >> 6) == 1)
            { /* CSD v2 */
                cs = csd[9] + ((WORD) csd[8] << 8)
                        + ((DWORD) (csd[7] & 63) << 16) + 1;
                *(LBA_t*) buff = cs << 10;
            }
            else
            { /* CSD v1 */
                n = (csd[5] & 15) + ((csd[10] & 128) >> 7) + ((csd[9] & 3) << 1)
                        + 2;
                cs = (csd[8] >> 6) + ((WORD) csd[7] << 2)
                        + ((WORD) (csd[6] & 3) << 10) + 1;
                *(LBA_t*) buff = cs << (n - 9);
            }
            res = RES_OK;
        }
        break;

    case GET_BLOCK_SIZE:
        *(DWORD*) buff = 128;
        res = RES_OK;
        break;

    default:
        res = RES_PARERR;
        break;
    }

    deselect();
    return res;
}
#endif
