/* SPDX-License-Identifier: MIT
 *
 * agx16 RTKit client: the minimal Apple RTKit management protocol the G16 25G83 GPU firmware
 * needs (RUN, wake, HELLO/version, endpoint map, AP power, the firmware-placed EP1 crash buffer,
 * endpoint start), over the ASC mailbox. Written for this project from the protocol as recorded
 * on the Air (runs/gpu-fw-boot/20261203-185548/probe.json): no third-party RTKit code, so the
 * Windows driver can use it under MIT.
 *
 * Mailbox (ASC base + 0x8000): A2I control +0x110, send +0x800/+0x808; I2A control +0x114,
 * receive +0x830/+0x838. Control bits: ENABLE 0, FULL 16, EMPTY 17. CPU control +0x44 (RUN 4).
 * Management message type in bits 59:52.
 */
#include "agx16_session.h"

#define ASC_CPU_CONTROL 0x44
#define ASC_RUN 0x10
#define MBOX 0x8000
#define A2I_CONTROL (MBOX + 0x110)
#define A2I_SEND0 (MBOX + 0x800)
#define A2I_SEND1 (MBOX + 0x808)
#define I2A_CONTROL (MBOX + 0x114)
#define I2A_RECV0 (MBOX + 0x830)
#define I2A_RECV1 (MBOX + 0x838)
#define CTL_ENABLE (1u << 0)
#define CTL_FULL (1u << 16)
#define CTL_EMPTY (1u << 17)

#define TYPE(m) ((uint32_t)((m) >> 52) & 0xff)
#define MSG(t) ((uint64_t)(t) << 52)
#define T_HELLO 1
#define T_HELLO_ACK 2
#define T_START_EP 5
#define T_IOP_POWER 6
#define T_IOP_POWER_ACK 7
#define T_EPMAP 8
#define T_AP_POWER 0xb
#define EPMAP_DONE (1ull << 51)
#define POWER_INIT 0x220
#define POWER_ON 0x20

static int mbox_send(struct agx16_session *s, uint8_t ep, uint64_t msg)
{
   uint64_t t = s->ops->now_us(s->ctx);
   while (s->ops->rd32(s->ctx, s->r.asc + A2I_CONTROL) & CTL_FULL)
      if (s->ops->now_us(s->ctx) - t > 200000)
         return -1;
   s->ops->wr64(s->ctx, s->r.asc + A2I_SEND0, msg);
   s->ops->wr64(s->ctx, s->r.asc + A2I_SEND1, ep);
   return 0;
}

static int mbox_recv(struct agx16_session *s, uint8_t *ep, uint64_t *msg)
{
   if (s->ops->rd32(s->ctx, s->r.asc + I2A_CONTROL) & CTL_EMPTY)
      return 0;
   *msg = s->ops->rd64(s->ctx, s->r.asc + I2A_RECV0);
   *ep = (uint8_t)s->ops->rd64(s->ctx, s->r.asc + I2A_RECV1);
   return 1;
}

/* Handle one system-endpoint message; returns 1 if it was an application message. */
static int system_message(struct agx16_session *s, uint8_t ep, uint64_t msg)
{
   struct agx16_rtkit *k = &s->rtkit;
   if (ep >= 0x20)
      return 1;
   if (ep == 0) {
      switch (TYPE(msg)) {
      case T_IOP_POWER_ACK:
         k->iop_power = (uint32_t)(msg & 0xffff);
         break;
      case T_AP_POWER:
         k->ap_power = (uint32_t)(msg & 0xffff);
         break;
      default:
         k->unexpected++;
      }
   } else if (ep == 1) {
      /* Crash log: a buffer request (type 1) naming the firmware's own buffer, or a crash. */
      if (TYPE(msg) == 1 && (msg & 0x3ffffffffffull)) {
         k->crash_buffer = msg & 0x3ffffffffffull;
         k->crash_buffer_bytes = (uint32_t)((msg >> 44) & 0xff) << 12;
      } else {
         k->crashed = true;
         k->crash_message = msg;
      }
   } else {
      k->unexpected++;
   }
   return 0;
}

int agx16_rtkit_recv(struct agx16_session *s, uint8_t *ep, uint64_t *msg)
{
   uint8_t e;
   uint64_t m;
   while (mbox_recv(s, &e, &m)) {
      if (system_message(s, e, m)) {
         *ep = e;
         *msg = m;
         return 1;
      }
   }
   return s->rtkit.crashed ? -1 : 0;
}

int agx16_rtkit_send(struct agx16_session *s, uint8_t ep, uint64_t msg)
{
   return mbox_send(s, ep, msg);
}

/* Wait for one management message of `type` on EP 0, servicing EP 1 meanwhile. */
static int wait_mgmt(struct agx16_session *s, uint32_t type, uint64_t *out, uint32_t timeout_ms)
{
   uint64_t t = s->ops->now_us(s->ctx);
   for (;;) {
      uint8_t ep;
      uint64_t msg;
      if (mbox_recv(s, &ep, &msg)) {
         if (ep == 0 && TYPE(msg) == type) {
            *out = msg;
            return 0;
         }
         system_message(s, ep, msg);
         if (s->rtkit.crashed)
            return -2;
         continue;
      }
      if (s->ops->now_us(s->ctx) - t > (uint64_t)timeout_ms * 1000)
         return -1;
      s->ops->udelay(s->ctx, 50);
   }
}

int agx16_rtkit_boot(struct agx16_session *s)
{
   struct agx16_rtkit *k = &s->rtkit;
   agx16_memset(k, 0, sizeof(*k));
   const struct agx16_platform_ops *o = s->ops;
   for (uint64_t reg = A2I_CONTROL; reg <= I2A_CONTROL; reg += 4) {
      uint32_t c = o->rd32(s->ctx, s->r.asc + reg);
      if (!(c & CTL_ENABLE))
         o->wr32(s->ctx, s->r.asc + reg, c | CTL_ENABLE);
   }
   /* RUN, then wake (IOP power INIT), as aurora's 25G83 start does. */
   o->wr32(s->ctx, s->r.asc + ASC_CPU_CONTROL, o->rd32(s->ctx, s->r.asc + ASC_CPU_CONTROL) | ASC_RUN);
   if (mbox_send(s, 0, MSG(T_IOP_POWER) | POWER_INIT))
      return -1;
   uint64_t msg;
   if (wait_mgmt(s, T_HELLO, &msg, 1000))
      return -2;
   uint32_t lo = (uint32_t)(msg & 0xffff), hi = (uint32_t)((msg >> 16) & 0xffff);
   uint32_t v = hi < 12 ? hi : 12;
   if (lo > 12 || hi < 11)
      return -3;
   k->version = v;
   if (mbox_send(s, 0, MSG(T_HELLO_ACK) | ((uint64_t)v << 16) | v))
      return -4;
   for (;;) {
      if (wait_mgmt(s, T_EPMAP, &msg, 1000))
         return -5;
      uint32_t bitmap = (uint32_t)msg, base = (uint32_t)((msg >> 32) & 7);
      for (int i = 0; i < 32; i++)
         if (bitmap & (1u << i))
            k->endpoints[base] |= 1u << i;
      bool done = (msg & EPMAP_DONE) != 0;
      if (mbox_send(s, 0, MSG(T_EPMAP) | ((uint64_t)base << 32) | (done ? EPMAP_DONE : 1)))
         return -6;
      if (done)
         break;
   }
   /* The crash log endpoint, then AP power on. */
   if (k->endpoints[0] & 2)
      if (mbox_send(s, 0, MSG(T_START_EP) | (1ull << 32) | 2))
         return -7;
   if (mbox_send(s, 0, MSG(T_AP_POWER) | POWER_ON))
      return -8;
   uint64_t t = o->now_us(s->ctx);
   while (k->iop_power != POWER_ON || k->ap_power != POWER_ON) {
      uint8_t ep;
      if (mbox_recv(s, &ep, &msg))
         system_message(s, ep, msg);
      if (k->crashed)
         return -9;
      if (o->now_us(s->ctx) - t > 3000000)
         return -10;
      o->udelay(s->ctx, 50);
   }
   /* The 25G83 firmware names its own crash buffer (a PA in DATA); wait for it briefly. */
   t = o->now_us(s->ctx);
   while (!k->crash_buffer && o->now_us(s->ctx) - t < 1000000) {
      uint8_t ep;
      if (mbox_recv(s, &ep, &msg))
         system_message(s, ep, msg);
      o->udelay(s->ctx, 50);
   }
   if (!k->crash_buffer)
      return -11;
   if (!(k->endpoints[1] & 3))
      return -12; /* EP 0x20 and 0x21 must be offered */
   if (mbox_send(s, 0, MSG(T_START_EP) | (0x20ull << 32) | 2) ||
       mbox_send(s, 0, MSG(T_START_EP) | (0x21ull << 32) | 2))
      return -13;
   return 0;
}
