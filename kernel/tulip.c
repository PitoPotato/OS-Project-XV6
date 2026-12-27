//
// A driver for qemu's "tulip" DEC 21143 NIC.
//
// see: Digital Semiconductor 21143 PCI/CardBus 10/100-Mb/s Ethernet
//      LAN Controller Hardware Reference Manual
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "net.h"

#define RING_SIZE 4
#define RX_BUFFER_SIZE 1020
#define ETHERNET_FCS_SIZE 4

#define CSR_TX_POLL    0x08
#define CSR_RX_POLL    0x10
#define CSR_RX_BASE    0x18
#define CSR_TX_BASE    0x20
#define CSR_STATUS     0x28
#define CSR_OP_MODE    0x30
#define CSR_INTR_MASK  0x38

#define CSR5_INTR_FLAGS    0x1ffffU
#define CSR6_STORE_FORWARD (1U << 25)
#define CSR6_START_TX      (1U << 13)
#define CSR6_PROMISCUOUS   (1U << 6)
#define CSR6_START_RX      (1U << 1)
#define CSR7_NORMAL_INTR   (1U << 16)
#define CSR7_RX_INTR       (1U << 6)
#define CSR7_TX_INTR       (1U << 0)
#define TULIP_INTRS        (CSR7_NORMAL_INTR | CSR7_RX_INTR | CSR7_TX_INTR)

#define DESC_OWN      (1U << 31)
#define RX_END_RING   (1U << 25)
#define RX_FRAME_LEN  0x3fffU
#define RX_LEN_SHIFT  16
#define RX_ERROR      (1U << 15)
#define RX_FIRST      (1U << 9)
#define RX_LAST       (1U << 8)
#define TX_INT_DONE   (1U << 31)
#define TX_LAST       (1U << 30)
#define TX_FIRST      (1U << 29)
#define TX_END_RING   (1U << 25)
#define TX_BUFFER_MAX 0x7ff

struct tulip_rx_desc {
  uint32 status;
  uint32 control;
  uint32 addr1;
  uint32 addr2;
};

struct tulip_tx_desc {
  uint32 status;
  uint32 control;
  uint32 addr1;
  uint32 addr2;
};

static volatile struct tulip_rx_desc rx_ring[RING_SIZE] __attribute__((aligned(16)));
static volatile struct tulip_tx_desc tx_ring[RING_SIZE] __attribute__((aligned(16)));
static char *rx_bufs[RING_SIZE];
static char *tx_bufs[RING_SIZE];
static int rx_next;
static int tx_next;
// Serializes ring and buffer updates between tulip_xmit() and tulip_intr().
static struct spinlock tulip_lock;
static volatile uchar *csr_base;

static volatile uint32 *
tulip_reg(int offset)
{
  return (volatile uint32 *)(csr_base + offset);
}

static uint32
tulip_dma_addr(const volatile void *p)
{
  return (uint32)(uint64)p;
}

void
tulip_init(volatile uint64 *csrs)
{
  csr_base = (volatile uchar *)csrs;
  initlock(&tulip_lock, "tulip");

  for(int i = 0; i < RING_SIZE; i++){
    if (i == RING_SIZE - 1)
      tx_ring[i].control = TX_END_RING;
    rx_bufs[i] = kalloc();
    if(rx_bufs[i] == 0)
      panic("tulip_init: no receive buffer");
    rx_ring[i].addr1 = tulip_dma_addr(rx_bufs[i]);
    rx_ring[i].control = RX_BUFFER_SIZE;
    if (i == RING_SIZE - 1)
      rx_ring[i].control |= RX_END_RING;
    rx_ring[i].status = DESC_OWN;
  }

  io_fence();
  *tulip_reg(CSR_RX_BASE) = tulip_dma_addr(rx_ring);
  *tulip_reg(CSR_TX_BASE) = tulip_dma_addr(tx_ring);
  *tulip_reg(CSR_INTR_MASK) = TULIP_INTRS;
  *tulip_reg(CSR_OP_MODE) = CSR6_STORE_FORWARD | CSR6_START_TX |
                           CSR6_PROMISCUOUS | CSR6_START_RX;
}

static int
tulip_reclaim_tx(int slot)
{
  if (tx_ring[slot].status & DESC_OWN)
    return -1;
  if (tx_bufs[slot] != 0) {
    io_fence();
    kfree(tx_bufs[slot]);
    tx_bufs[slot] = 0;
  }
  return 0;
}

int
tulip_xmit(char *buf, int len)
{
  if (len <= 0 || len > TX_BUFFER_MAX)
    return -1;

  acquire(&tulip_lock);
  int slot = tx_next;
  if (tulip_reclaim_tx(slot) < 0) {
    release(&tulip_lock);
    return -1;
  }
  tx_bufs[slot] = buf;
  tx_ring[slot].addr1 = tulip_dma_addr(buf);
  tx_ring[slot].control = (tx_ring[slot].control & TX_END_RING) |
                          TX_FIRST | TX_LAST | TX_INT_DONE | len;
  io_fence();
  tx_ring[slot].status = DESC_OWN;
  tx_next = (slot + 1) % RING_SIZE;
  io_fence();
  *tulip_reg(CSR_TX_POLL) = 1;

  release(&tulip_lock);
  return 0;
}

void
tulip_intr(void)
{
  struct {
    char *buf;
    int len;
  } received[RING_SIZE];
  int count = 0;

  acquire(&tulip_lock);
  uint32 status = *tulip_reg(CSR_STATUS);
  *tulip_reg(CSR_STATUS) = (status & CSR5_INTR_FLAGS) | TULIP_INTRS;
  io_fence();

  for(int i = 0; i < RING_SIZE; i++)
    tulip_reclaim_tx(i);

  for (int i = 0; i < RING_SIZE; i++) {
    int slot = rx_next;
    uint32 rx_status = rx_ring[slot].status;
    if (rx_status & DESC_OWN)
      break;

    uint32 frame_len = (rx_status >> RX_LEN_SHIFT) & RX_FRAME_LEN;
    if ((rx_status & (RX_ERROR | RX_FIRST | RX_LAST)) == (RX_FIRST | RX_LAST) &&
        frame_len >= sizeof(struct eth) + ETHERNET_FCS_SIZE &&
        frame_len <= RX_BUFFER_SIZE) {
      char *replacement = kalloc();
      if (replacement != 0) {
        received[count].buf = rx_bufs[slot];
        received[count].len = frame_len - ETHERNET_FCS_SIZE;
        count++;
        rx_bufs[slot] = replacement;
        rx_ring[slot].addr1 = tulip_dma_addr(replacement);
      }
    }

    io_fence();
    rx_ring[slot].status = DESC_OWN;
    rx_next = (slot + 1) % RING_SIZE;
  }

  io_fence();
  *tulip_reg(CSR_RX_POLL) = 1;
  release(&tulip_lock);

  // net_rx() may send an ARP reply through tulip_xmit().
  for (int i=0; i<count; i++)
    net_rx(received[i].buf, received[i].len);
}

