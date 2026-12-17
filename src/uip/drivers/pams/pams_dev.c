#include "uip.h"
#include "pams_dev.h"

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

// 200 Hz system timer
#define HZ200 (*(volatile long *)0x4baL)

// Dynamic base address
static uint32_t pams_base = 0;

#define RCP_RDP ((volatile uint16_t *)(pams_base + 0xFFF0UL))
#define RCP_RAP ((volatile uint16_t *)(pams_base + 0xFFF2UL))
#define LANCE_EEPROM ((volatile uint8_t *)(pams_base + 0xFFFDUL))
#define LANCE_MEM ((volatile uint8_t *)(pams_base + 0xFFFFUL))
#define RCP_MEMBOT (pams_base)

// LANCE registers and bits
#define CSR0 0
#define CSR1 1
#define CSR2 2
#define CSR3 3

#define CSR0_INIT 0x0001
#define CSR0_STRT 0x0002
#define CSR0_STOP 0x0004
#define CSR0_TDMD 0x0008
#define CSR0_TXON 0x0010
#define CSR0_RXON 0x0020
#define CSR0_INTR 0x0080
#define CSR0_IDON 0x0100
#define CSR0_TINT 0x0200
#define CSR0_RINT 0x0400
#define CSR0_MERR 0x0800
#define CSR0_MISS 0x1000
#define CSR0_CERR 0x2000
#define CSR0_BABL 0x4000
#define CSR0_ERR 0x8000

#define CSR3_ACON 0x0002
#define CSR3_BSWP 0x0004

// Descriptor bits
#define ENP 0x0100
#define STP 0x0200
#define ERR 0x4000
#define OWN 0x8000

// Ring buffer configuration (must be power of 2)
#define RECVBUFFS 16
#define XMITBUFFS 4
#define RECVRLEN (0x04 << 5)
#define XMITRLEN (0x02 << 5)
#define MAXPKTLEN 1518
#define MIN_LEN 60

#define TOTAL_HEADER_LENGTH (UIP_TCPIP_HLEN + UIP_LLH_LEN)

typedef struct
{
    uint16_t drp_lo;
    uint8_t len;
    uint8_t drp_hi;
} DRP;

typedef struct
{
    uint16_t mode;
    uint8_t haddr[6];
    uint32_t laf[2];
    DRP rdrp;
    DRP tdrp;
} LNCINIT;

typedef struct
{
    uint16_t ladr;
    uint16_t tmd1;
    uint16_t tmd2;
    uint16_t tmd3;
} TMD;

typedef struct
{
    uint16_t ladr;
    uint16_t rmd1;
    uint16_t rmd2;
    int16_t mcnt;
} RMD;

typedef struct
{
    uint8_t data[MAXPKTLEN];
} PKTBUF;

typedef struct
{
    LNCINIT init;
    TMD tmd[XMITBUFFS];
    RMD rmd[RECVBUFFS];
} LNCMEM;

#define PPKT ((PKTBUF *)(((uint32_t)RCP_MEMBOT + sizeof(LNCMEM) + 7) & ~7UL))

static uint8_t snd_ring_idx = 0;
static uint8_t rcv_ring_idx = 0;
static bool card_initialized = false;

static volatile int probe_stage = 0;
static volatile uint16_t probe_val1 = 0;
static volatile uint16_t probe_val2 = 0;

static void pams_probe_c(void)
{
    volatile uint16_t *rdp = RCP_RDP;
    volatile uint16_t *rap = RCP_RAP;
    volatile uint16_t *mem16 = (volatile uint16_t *)RCP_MEMBOT;
    volatile uint8_t *mem8 = (volatile uint8_t *)RCP_MEMBOT;

    probe_stage = 1;
    (void)*LANCE_MEM;

    probe_stage = 2;
    *rap = CSR0;
    *rdp = CSR0_STOP;
    probe_val1 = *rdp;
    if (probe_val1 != CSR0_STOP)
        return;

    probe_stage = 3;
    *rdp = (uint16_t)~(CSR0_INIT | CSR0_STRT);
    probe_val1 = *rdp;
    if (probe_val1 != CSR0_STOP)
        return;

    probe_stage = 4;
    *rap = 0xFFFF;
    probe_val2 = *rap;
    if ((probe_val2 & 0x0003) != 3)
        return;

    *rap = CSR0;

    probe_stage = 5;
    for (uint32_t i = 0; i < 256; i++)
    {
        mem16[i] = (uint16_t)i;
        if (mem16[i] != (uint16_t)i)
        {
            probe_val1 = mem16[i];
            return;
        }
        mem8[i * 2] = (uint8_t)(i & 0xFF);
        if (mem8[i * 2] != (uint8_t)(i & 0xFF))
        {
            probe_val1 = mem8[i * 2];
            return;
        }
    }

    probe_stage = 99;
}

static bool pams_try_address(uint32_t base_addr)
{
    pams_base = base_addr;
    probe_stage = 0;
    probe_val1 = 0;
    probe_val2 = 0;

    asm volatile(
        "movem.l d0-d7/a0-a6, -(sp)     \n\t"
        "move.w  sr, -(sp)              \n\t"
        "ori.w   #0x0700, sr            \n\t"
        "move.l  0x00000008.w, a5       \n\t"
        "lea     1f(pc), a0             \n\t"
        "move.l  a0, 0x00000008.w       \n\t"
        "move.l  sp, a6                 \n\t"
        "jsr     (%0)                   \n\t"
        "1:                             \n\t"
        "move.l  a5, 0x00000008.w       \n\t"
        "move.l  a6, sp                 \n\t"
        "move.w  (sp)+, sr              \n\t"
        "movem.l (sp)+, d0-d7/a0-a6     \n\t"
        :
        : "a"(pams_probe_c)
        : "memory");

    if (probe_stage == 99)
    {
        return true;
    }

    if (probe_stage > 2 || probe_val1 != 0)
    {
        printf("PAMs VME: Probe 0x%08lx failed at stage %d (val1=0x%04x, val2=0x%04x)\r\n",
               (unsigned long)base_addr, probe_stage, probe_val1, probe_val2);
    }

    return false;
}

static bool pams_probe_hw(void)
{
    static const uint32_t candidate_bases[] = {
        0xFECF0000UL,
        0x00A00000UL,
        0x00AF0000UL,
        0x00BF0000UL,
        0x00CF0000UL,
        0x00DF0000UL,
        0x00C00000UL,
        0x00B00000UL};

    // Short settling delay (20 ms) before VME bus access
    long wait_until = HZ200 + 4;
    while (HZ200 - wait_until < 0)
    {
    }

    for (size_t i = 0; i < sizeof(candidate_bases) / sizeof(candidate_bases[0]); i++)
    {
        if (pams_try_address(candidate_bases[i]))
        {
            return true;
        }
    }

    return false;
}

static bool pams_reset_and_start(const uint8_t *macaddr)
{
    volatile LNCMEM *mem = (volatile LNCMEM *)RCP_MEMBOT;
    volatile uint16_t *rdp = RCP_RDP;
    volatile uint16_t *rap = RCP_RAP;

    (void)*LANCE_MEM;

    *rap = CSR0;
    *rdp = CSR0_STOP;

    mem->init.mode = 0;

    // Byte-swap MAC address for LANCE init block
    for (int i = 0; i < 6; i++)
    {
        mem->init.haddr[i ^ 1] = macaddr[i];
    }

    mem->init.laf[0] = 0x00000000UL;
    mem->init.laf[1] = 0x00000000UL;

    mem->init.rdrp.drp_lo = (uint16_t)offsetof(LNCMEM, rmd[0]);
    mem->init.rdrp.drp_hi = 0;
    mem->init.rdrp.len = RECVRLEN;

    mem->init.tdrp.drp_lo = (uint16_t)offsetof(LNCMEM, tmd[0]);
    mem->init.tdrp.drp_hi = 0;
    mem->init.tdrp.len = XMITRLEN;

    snd_ring_idx = 0;
    for (int i = 0; i < XMITBUFFS; i++)
    {
        uint32_t buf_addr = (uint32_t)(PPKT + i);
        mem->tmd[i].ladr = (uint16_t)(buf_addr & 0xFFFFUL);
        mem->tmd[i].tmd1 = 0;
        mem->tmd[i].tmd2 = 0;
        mem->tmd[i].tmd3 = 0;
    }

    rcv_ring_idx = 0;
    for (int i = 0; i < RECVBUFFS; i++)
    {
        uint32_t buf_addr = (uint32_t)(PPKT + XMITBUFFS + i);
        mem->rmd[i].ladr = (uint16_t)(buf_addr & 0xFFFFUL);
        mem->rmd[i].rmd1 = OWN;
        mem->rmd[i].rmd2 = (uint16_t)(-MAXPKTLEN);
        mem->rmd[i].mcnt = 0;
    }

    *rap = CSR3;
    *rdp = CSR3_BSWP | CSR3_ACON;

    *rap = CSR2;
    *rdp = 0;
    *rap = CSR1;
    *rdp = 0;

    *rap = CSR0;
    *rdp = CSR0_STRT | CSR0_INIT;

    long timeout = HZ200 + 400;
    while (!(*rdp & CSR0_IDON) && (HZ200 - timeout < 0))
    {
    }

    uint16_t final_csr0 = *rdp;
    if ((final_csr0 & (CSR0_IDON | CSR0_ERR)) != CSR0_IDON)
    {
        printf("PAMs VME: LANCE init failed (CSR0=0x%04x)\r\n", final_csr0);
        *rdp = CSR0_STOP;
        return false;
    }

    *rdp = CSR0_IDON;
    return true;
}

bool PAMSdev_init(uint8_t *macaddr, uint32_t cpu_type)
{
    (void)cpu_type;

    printf("\r\nPAMs VME driver (built %s %s)\r\n", __DATE__, __TIME__);

    if (!pams_probe_hw())
    {
        printf("PAMs VME: Board not found! (last stage=%d, val1=0x%04x)\r\n",
               probe_stage, probe_val1);
        return false;
    }

    printf("PAMs VME: Found at 0x%08lx\r\n", (unsigned long)pams_base);

    volatile uint16_t *rdp = RCP_RDP;
    volatile uint16_t *rap = RCP_RAP;
    *rap = CSR0;
    *rdp = CSR0_STOP;

    // Read MAC address nibble-wise from EEPROM
    volatile uint16_t *eemem = (volatile uint16_t *)RCP_MEMBOT;
    (void)*LANCE_EEPROM;
    for (int i = 0; i < 6; i++)
    {
        macaddr[i] = (uint8_t)(((eemem[i << 1] & 0x0F) << 4) | (eemem[(i << 1) + 1] & 0x0F));
    }
    // Switch back to dual-ported RAM
    (void)*LANCE_MEM;

    printf("PAMs VME: MAC %02x:%02x:%02x:%02x:%02x:%02x\r\n",
           macaddr[0], macaddr[1], macaddr[2], macaddr[3], macaddr[4], macaddr[5]);

    if (!pams_reset_and_start(macaddr))
    {
        return false;
    }

    card_initialized = true;
    return true;
}

void PAMSdev_send(void)
{
    if (!card_initialized || uip_len == 0)
        return;

    volatile LNCMEM *mem = (volatile LNCMEM *)RCP_MEMBOT;
    volatile uint16_t *rdp = RCP_RDP;
    volatile TMD *tmd = &mem->tmd[snd_ring_idx];

    long timeout = HZ200 + 200;
    while ((tmd->tmd1 & OWN) && (HZ200 - timeout < 0))
    {
    }
    if (tmd->tmd1 & OWN)
    {
        return;
    }

    uint8_t *dst = (uint8_t *)(PPKT + snd_ring_idx);
    uint16_t len = uip_len;

    if (len > MAXPKTLEN)
    {
        len = MAXPKTLEN;
    }

    if (len <= TOTAL_HEADER_LENGTH)
    {
        memcpy(dst, uip_buf, len);
    }
    else
    {
        memcpy(dst, uip_buf, TOTAL_HEADER_LENGTH);
        memcpy(dst + TOTAL_HEADER_LENGTH, uip_appdata, len - TOTAL_HEADER_LENGTH);
    }

    if (len < MIN_LEN)
    {
        memset(dst + len, 0, MIN_LEN - len);
        len = MIN_LEN;
    }
    if (len & 1)
    {
        dst[len] = 0;
        len++;
    }

    tmd->tmd2 = (uint16_t)(-len);
    tmd->tmd3 = 0;
    tmd->tmd1 = STP | ENP | OWN;

    *rdp = CSR0_TDMD;

    snd_ring_idx = (snd_ring_idx + 1) & (XMITBUFFS - 1);
}

unsigned int PAMSdev_poll(void)
{
    if (!card_initialized)
        return 0;

    volatile LNCMEM *mem = (volatile LNCMEM *)RCP_MEMBOT;
    volatile uint16_t *rdp = RCP_RDP;
    volatile RMD *rmd = &mem->rmd[rcv_ring_idx];

    uint16_t csr0 = *rdp;
    if (csr0 & (CSR0_ERR | CSR0_RINT | CSR0_TINT))
    {
        *rdp = csr0 & (CSR0_BABL | CSR0_CERR | CSR0_MISS | CSR0_MERR | CSR0_RINT | CSR0_TINT);
    }

    if (rmd->rmd1 & OWN)
    {
        return 0;
    }

    unsigned int pktlen = 0;

    if ((rmd->rmd1 & (ERR | STP | ENP)) == (STP | ENP))
    {
        if (rmd->mcnt > 4)
        {
            pktlen = (unsigned int)(rmd->mcnt - 4);
            if (pktlen <= UIP_BUFSIZE)
            {
                const uint8_t *src = (const uint8_t *)(PPKT + XMITBUFFS + rcv_ring_idx);
                memcpy(uip_buf, src, pktlen);
            }
            else
            {
                pktlen = 0;
            }
        }
    }
    rmd->mcnt = 0;
    rmd->rmd2 = (uint16_t)(-MAXPKTLEN);
    rmd->rmd1 = OWN;
    rcv_ring_idx = (rcv_ring_idx + 1) & (RECVBUFFS - 1);
    return pktlen;
}
void PAMSdev_done(void)
{
    if (!card_initialized)
        return;
    volatile uint16_t *rdp = RCP_RDP;
    volatile uint16_t *rap = RCP_RAP;
    *rap = CSR0;
    *rdp = CSR0_STOP;
    card_initialized = false;
}
