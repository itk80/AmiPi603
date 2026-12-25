/* SPDX-License-Identifier: MPL-2.0 */
// Independent register/ring consumer. DMA accesses use a separate memory image:
// CPU stores are invisible until publish(), device stores until acquire().
#include "model.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#define BASE UINT64_C(0x800000000)
static void* memory(struct Model* m, uint64_t bus, size_t n)
{
    assert(bus >= BASE && bus - BASE <= sizeof(*m->host));
    assert(n <= sizeof(*m->host) - (bus - BASE));
    return m->memory + (bus - BASE);
}
static void emit(struct Model* m, uint64_t ptr, unsigned status, uint32_t control)
{
    assert(m->event_pending < 63);
    uint8_t* e = memory(m, m->event_base + 16 * m->event_next, 16);
    usbPutLe64(e, ptr); usbPutLe32(e + 8, status); usbPutLe32(e + 12, control | m->event_cycle);
    m->event_pending++;
    if (++m->event_next == 64) { m->event_next = 0; m->event_cycle ^= 1; m->event_wraps++; }
}
static void transferEvent(struct Model* m, unsigned slot, unsigned ep, uint64_t ptr, unsigned code, unsigned residue)
{
    if (m->no_completion) { return; }
    if (m->wrong_event) {
        m->wrong_event = 0;
        emit(m, ptr + 16, 1u << 24, 32u << 10 | slot << 24 | ep << 16);
    }
    emit(m, ptr, code << 24 | residue, 32u << 10 | slot << 24 | ep << 16);
}
static int nextTrb(struct Model* m, uint64_t* address, unsigned* cycle, uint8_t** trb, unsigned* wraps)
{
    for (unsigned i = 0; i < 2; i++) {
        assert(!(*address & 15));
        uint8_t* t = memory(m, *address, 16);
        uint32_t c = usbLe32(t + 12);
        if ((c & 1) != *cycle) { return 0; }
        if (((c >> 10) & 63) != 6) { *trb = t; return 1; }
        assert(c & 2); *address = usbLe64(t); *cycle ^= 1; (*wraps)++;
    }
    assert(!"link loop"); return 0;
}
static struct ModelDevice* childOf(struct Model* m, struct ModelDevice* hub, unsigned port)
{
    for (unsigned i = 0; i < MODEL_DEVICES; i++) {
        if (m->dev[i].parent == (unsigned)(hub - m->dev) + 1 && m->dev[i].hub_port == port) { return &m->dev[i]; }
    }
    return 0;
}
static struct ModelDevice* parentOf(struct Model* m, struct ModelDevice* d) { return d->parent ? &m->dev[d->parent - 1] : 0; }
static void commands(struct Model* m)
{
    uint8_t* t;
    while (nextTrb(m, &m->command, &m->command_cycle, &t, &m->command_wraps)) {
        uint64_t at = m->command, p = usbLe64(t);
        uint32_t c = usbLe32(t + 12); unsigned type = (c >> 10) & 63, slot = c >> 24, ep = c >> 16 & 31;
        unsigned code = 1; m->command += 16;
        if(type==m->command_fail_type && (!m->command_fail_hub || m->dev[m->slots[slot]].is_hub)) { code=m->command_fail_code; }
        else if (type == 23) {
            assert(!slot && !ep && !p); /* No Op Command */
        }
        else if (type == 9) {
            unsigned most = m->registers[1] & 255; assert(most <= MODEL_SLOTS);
            for (slot = 1; slot <= most && (m->allocated & 1u << slot); slot++) {}
            assert(slot <= most); m->allocated |= 1u << slot;
        } else {
            assert(slot && slot <= MODEL_SLOTS && (m->allocated & 1u << slot));
            if (type == 10) {
                m->allocated &= ~(1u << slot); memset(m->ep[slot], 0, sizeof(m->ep[slot]));
                m->dev[m->slots[slot]].int_at[0] = m->dev[m->slots[slot]].int_at[1] = 0;
            } else if (type == 11 || type == 12 || type == 13) {
                assert(!(p & 63)); uint8_t* ctx = memory(m, p, 4096);
                unsigned stride = m->registers[16 / 4] & 4 ? 64 : 32;
                uint32_t add = usbLe32(ctx + 4);
                uint64_t dcbaa = (uint64_t)m->registers[(0x40 + 0x34) / 4] << 32 |
                                m->registers[(0x40 + 0x30) / 4];
                uint64_t output = usbLe64(memory(m, dcbaa + slot * 8, 8));
                if (type == 11) {
                    assert(add == 3); unsigned port = usbLe32(ctx + stride + 4) >> 16 & 255;
                    assert(port >= 1 && port <= 2);
                    unsigned route=usbLe32(ctx+stride)&0xfffff;
                    /* The route string names one hub port per tier, lowest nibble nearest the root. */
                    struct ModelDevice* at=&m->dev[port-1];
                    for(unsigned x=route;x;x>>=4) {
                        assert((x&15) && at->is_hub && at->configured && at->slot);
                        at=childOf(m,at,x&15);assert(at && at->connected);
                    }
                    assert(!at->parent==!route);
                    unsigned tt=usbLe32(ctx+stride+8)&65535,expect=0;
                    if(route) {
                        assert(m->hub_configures && !(usbLe32(ctx+stride)&(1u<<25)));
                        assert(((usbLe32(ctx+stride+8)>>16)&3)==0); /* TTT belongs to the hub. */
                        /* Low and full speed: the nearest high speed hub upstream and the port on it. */
                        if(at->speed==1 || at->speed==2) {
                            for(struct ModelDevice* c=at,*p=parentOf(m,at);p;c=p,p=parentOf(m,p))
                                if(p->speed==3) {expect=p->slot | c->hub_port<<8;break;}
                        }
                        assert(tt==expect);
                    }
                    assert(((usbLe32(ctx+stride)>>20)&15)==at->speed);
                    unsigned device=(unsigned)(at-m->dev);
                    at->seen_route=route;at->seen_tt=tt;at->addressed++;
                    m->slots[slot]=device;m->dev[device].slot=slot;
                }
                if(type==12)assert(add&1); /* xHCI Configure Endpoint requires A0. */
                if(add&1) {
                    assert(!usbLe32(ctx+stride+12)); /* Input Slot State/address are reserved. */
                    if(usbLe32(ctx+stride)&(1u<<26)) {
                        struct ModelDevice* hub=&m->dev[m->slots[slot]];
                        assert(type==12 && add==1 && hub->configured && hub->is_hub);
                        assert((usbLe32(ctx+stride+4)>>24)==hub->hub_ports);
                        assert((usbLe32(ctx+stride)>>27)==1 && !(usbLe32(ctx+stride)&(1u<<25)));
                        assert(((usbLe32(ctx+stride+8)>>16)&3)==hub->hub_ttt);
                        m->hub_configures++;
                    }
                }
                for (unsigned e = 0; e < 32; e++) {
                    if (!(add & 1u << e)) { continue; }
                    uint8_t* input = ctx + (e + 1) * stride;
                    if (e && type != 13) {
                        uint64_t deq = usbLe64(input + 8);
                        assert((deq & 15) == 1); assert(usbLe32(input + 4) >> 16);
                        unsigned et = usbLe32(input + 4) >> 3 & 7;
                        struct ModelDevice* owner = &m->dev[m->slots[slot]];
                        assert(et == (e == 1 ? 4u : owner->hid ? 7u : e & 1 ? 6u : 2u));
                        if (owner->hid && e != 1) {
                            /* Interrupt IN: 2^n * 125 us, n in 3..10 below high speed; ESIT payload set. */
                            unsigned period = usbLe32(input) >> 16 & 255;
                            assert((e == 3 || e == 5) && period >= 3 && period <= 10);
                            assert(usbLe32(input + 16) >> 16 == usbLe32(input + 4) >> 16);
                            owner->int_period[e == 5] = period;
                        }
                        m->ep[slot][e] = (struct ModelEndpoint){deq & ~15ull, 1, 1};
                    }
                    memcpy(memory(m, output + e * stride, stride), input, stride);
                }
                if(add&1)usbPutLe32(memory(m,output+12,4),slot | (type==11?2u:3u)<<27);
            } else if (type == 14) {
                if (m->ep[slot][ep].state != 2) { code = 19; }
                else { m->ep[slot][ep].state = 3; }
            } else if (type == 15) {
                assert(m->ep[slot][ep].state == 1); m->ep[slot][ep].state = 3;
            } else if (type == 16) {
                assert(m->ep[slot][ep].state == 3);
                m->ep[slot][ep] = (struct ModelEndpoint){p & ~15ull, p & 1, 1};
            } else { assert(!"unimplemented command"); }
        }
        if (!m->no_completion) { emit(m, at, code << 24, 33u << 10 | slot << 24); }
    }
}
static unsigned control(struct Model* m, struct ModelDevice* d, uint64_t setup, uint8_t* data, unsigned size,
                        unsigned* actual)
{
    uint8_t type = setup, req = setup >> 8; unsigned value = setup >> 16 & 65535, index = setup >> 32 & 65535;
    assert(size == setup >> 48); *actual = size;
    if(m->control_fail && type==m->control_fail_type && req==m->control_fail_request &&
       (m->control_fail_index==65535 || index==m->control_fail_index))return m->control_fail_code;
    if(d->is_hub && type==0xa0 && req==6) {
        assert(value==0x2900 && size==9 && d->configured);
        uint8_t b[9]={(uint8_t)(7+2*(d->hub_ports/8+1)),0x29,(uint8_t)d->hub_ports,(uint8_t)(d->hub_ttt<<5),0,(uint8_t)d->hub_power_good,0,0,0xff};
        memcpy(data,b,9);return 1;
    }
    if(d->is_hub && (type==0x23 || type==0xa3)) {
        static struct ModelDevice nothing;
        assert(index>=1 && index<=d->hub_ports);struct ModelDevice* child=childOf(m,d,index);
        if(!child) { /* an empty port: powered, nothing else */
            memset(&nothing,0,sizeof(nothing));child=&nothing;
            if(type==0xa3)child->hub_power=1;
        }
        if(type==0xa3) {
            assert(req==0 && size==4 && child->hub_power);
            assert(m->now-child->powered_at >= (uint64_t)d->hub_power_good*2000);
            unsigned status=!!child->connected | child->hub_enabled<<1 | child->hub_power<<8 |
                (child->speed==3?1u<<10:child->speed==2?1u<<9:0) | child->hub_changes<<16;
            if(child->hub_reset_stuck)status|=16;
            usbPutLe32(data,status);
        } else if(req==3 && value==8) {
            assert(m->hub_configures);child->hub_power=1;child->powered_at=m->now;
            if(index==4)m->power_wait_active=1;
        }
        else if(req==3 && value==4) {child->hub_enabled=!!child->connected;child->hub_changes|=16;}
        else if(req==1 && value>=16 && value<=20)child->hub_changes&=~(1u<<(value-16));
        else assert(!"unknown hub request");
        return 1;
    }
    if (d->hid && type == 0x21 && (req == 0x0a || req == 0x0b)) {
        assert(!size && !value && index < (d->hid == 3 ? 2u : 1u) && d->configured);
        if (req == 0x0b) { d->hid_protocols |= 1u << index; return 1; }
        d->hid_idles |= 1u << index; return m->idle_stall ? 6 : 1;
    }
    if (req == 6) {
        uint8_t descriptor[] = {18,1,0,2,0,0,0,64,0x34,0x12,0x78,0x56,0,1,0,0,0,1};
        static const uint8_t keyboard[] = {9,2,34,0,1,1,0,0xa0,50, 9,4,0,0,1,3,1,1,0,
            9,0x21,0x11,1,0,1,0x22,63,0, 7,5,0x81,3,8,0,10};
        static const uint8_t receiver[] = {9,2,59,0,2,1,0,0xa0,50, 9,4,0,0,1,3,1,1,0,
            9,0x21,0x11,1,0,1,0x22,63,0, 7,5,0x81,3,8,0,10,
            9,4,1,0,1,3,1,2,0, 9,0x21,0x11,1,0,1,0x22,52,0, 7,5,0x82,3,4,0,2};
        if (d->hid && d->speed == 2) { descriptor[7] = 8; }
        uint8_t config[] = {9,2,32,0,1,1,0,0x80,50, 9,4,0,0,2,8,6,0x50,0,
                                        7,5,0x81,2,0,2,0, 7,5,2,2,0,2,0};
        uint8_t hub_config[] = {9,2,25,0,1,1,0,0xe0,0, 9,4,0,0,1,9,0,0,0,
                               7,5,0x81,3,1,0,12};
        uint8_t superspeed[] = {9,2,44,0,1,1,0,0x80,50, 9,4,0,0,2,8,6,0x50,0,
                               7,5,0x81,2,0,4,0, 6,48,3,0,0,0,
                               7,5,2,2,0,4,0, 6,48,3,0,0,0};
        if(d->is_hub) {descriptor[4]=9;descriptor[6]=d->speed==4?3:d->speed==3?1:0;config[14]=1;config[15]=9;config[16]=0;config[17]=0;}
        if (d->speed == 4) { descriptor[3] = 3; descriptor[7] = 9; }
        if (d->speed == 1) { config[22] = config[29] = 64; config[23] = config[30] = 0; }
        uint8_t with_interrupt[] = {9,2,39,0,1,1,0,0x80,50, 9,4,0,0,3,8,6,0x50,0,
                                    7,5,0x81,2,0,2,0, 7,5,2,2,0,2,0, 7,5,0x83,3,2,0,1};
        const uint8_t* conf = d->is_hub ? hub_config : d->speed == 4 ? superspeed : d->interrupt_ep ? with_interrupt : config;
        const uint8_t* src = value >> 8 == 1 ? descriptor : conf;
        unsigned length = value >> 8 == 1 ? sizeof(descriptor) : d->is_hub ? sizeof(hub_config) : d->speed == 4 ? sizeof(superspeed) : d->interrupt_ep ? sizeof(with_interrupt) : sizeof(config);
        if (d->hid && value >> 8 == 2) {
            src = d->hid == 1 ? keyboard : receiver; length = d->hid == 1 ? sizeof(keyboard) : sizeof(receiver);
        }
        assert(type == 0x80 && index == 0 && data);
        if (size > length) { *actual = length; }
        memcpy(data, src, *actual);
        if (m->malformed_descriptor && value >> 8 == 2 && size > 9) { data[9] = 0; }
    } else if (req == 9) {
        assert(type == 0 && value == 1 && !size); d->configured = 1;
    } else if (req == 0xfe) {
        assert(type == 0xa1 && size == 1 && index == 0);
        if (m->get_max_stall) { return 6; }
        data[0] = (uint8_t)d->max_lun;
    } else if (req == 0xff) {
        assert(type == 0x21 && !size && index == 0); d->phase = 0; m->resets++;
    } else if (req == 1) {
        assert(type == 2 && !size && !value && (index == 0x81 || index == 2)); m->clears++;
    } else { assert(!"unknown control request"); }
    return 1;
}
static unsigned bulk(struct Model* m, struct ModelDevice* d, int in, uint8_t* data, unsigned size, unsigned* actual)
{
    *actual = size;
    if (d->phase == 0) {
        assert(!in && size == 31 && usbLe32(data) == 0x43425355 && data[14] <= 16);
        if (m->stall_cbw) { m->stall_cbw--; return 6; }
        d->tag = usbLe32(data + 4); d->length = usbLe32(data + 8); d->lun = data[13];
        assert(d->lun <= d->max_lun); memcpy(d->cdb, data + 15, 16);
        d->status = d->residue = 0; d->phase = d->length ? 1 : 2;
        if (m->sense_once && d->cdb[0] != 3) {
            m->sense_once--; d->status = 1; d->sense_key = 6; d->asc = 0x28;
        }
        if (d->cdb[0] == 0x35) { d->syncs++; }
    } else if (d->phase == 1) {
        assert(size == d->length); d->phase = 2;
        if (m->unplug_data) {
            int reconnect = m->unplug_data == 2; m->unplug_data = 0;
            modelConnect(m, d->port, 0);
            if (reconnect) { modelConnect(m, d->port, 1); }
            return d->parent?4:255;
        }
        if (m->stall_data) { m->stall_data--; d->residue = size; d->status = 1; d->sense_key = 3; d->asc = 0x11; return 6; }
        if (d->status) { d->residue = size; *actual = 0; return 13; }
        switch (d->cdb[0]) {
            case 0x12:
                assert(in && size == 36); memset(data, 0, size); data[1] = 0x80; data[2] = 5; data[4] = 31;
                memcpy(data + 8, "MODEL   FILE DISK       0001", 28); break;
            case 3:
                assert(in && size == 18); memset(data, 0, size); data[0] = 0x70; data[2] = d->sense_key;
                data[7] = 10; data[12] = d->asc; d->sense_key = d->asc = 0; break;
            case 0x25:
                assert(in && size == 8); usbPutBe32(data, d->blocks - 1 > UINT32_MAX ? UINT32_MAX : (uint32_t)(d->blocks - 1));
                usbPutBe32(data + 4, d->block_bytes); break;
            case 0x9e:
                assert(in && size == 32 && d->cdb[1] == 0x10); memset(data, 0, size);
                usbPutBe64(data, d->blocks - 1); usbPutBe32(data + 8, d->block_bytes); break;
            case 0x28: case 0x2a: case 0x88: case 0x8a: {
                int wide = d->cdb[0] & 0x80;
                uint64_t lba = wide ? usbBe64(d->cdb + 2) : usbBe32(d->cdb + 2);
                unsigned count = wide ? usbBe32(d->cdb + 10) : d->cdb[7] * 256 + d->cdb[8];
                assert(size == count * d->block_bytes && count && lba < d->blocks && count <= d->blocks - lba);
                if (!d->disk[d->lun]) { d->disk[d->lun] = tmpfile(); assert(d->disk[d->lun]); }
                assert(in == !(d->cdb[0] & 2));
                assert(!fseeko(d->disk[d->lun], (off_t)(lba * d->block_bytes), SEEK_SET));
                if (in) {
                    size_t got = fread(data, 1, size, d->disk[d->lun]);
                    assert(!ferror(d->disk[d->lun])); memset(data + got, 0, size - got); d->reads++;
                } else { assert(fwrite(data, 1, size, d->disk[d->lun]) == size); d->writes++; }
                break;
            }
            default: assert(!"unknown SCSI data opcode");
        }
        if (m->short_data) { m->short_data--; *actual = size / 2; d->residue = size - *actual; return 13; }
    } else {
        assert(in && size == 13);
        if (m->stall_csw) { m->stall_csw--; return 6; }
        memset(data, 0, size); usbPutLe32(data, 0x53425355);
        usbPutLe32(data + 4, d->tag + !!m->bad_tag); m->bad_tag = 0;
        usbPutLe32(data + 8, m->bad_residue ? d->length + 1 : d->residue); m->bad_residue = 0;
        data[12] = m->phase_error ? 2 : d->status; m->phase_error = 0; d->phase = 0;
        if (m->short_csw) { m->short_csw--; *actual = 12; return 13; }
    }
    return 1;
}
static void transfers(struct Model* m, unsigned slot, unsigned endpoint)
{
    struct ModelDevice* d = &m->dev[m->slots[slot]];
    struct ModelEndpoint* ep = &m->ep[slot][endpoint];
    assert(d->connected && ep->state == 1);
    uint8_t* t; uint64_t setup = 0; unsigned control_code = 1;
    while (nextTrb(m, &ep->next, &ep->cycle, &t, &m->transfer_wraps)) {
        uint64_t at = ep->next, ptr = usbLe64(t); ep->next += 16;
        uint32_t c = usbLe32(t + 12), size = usbLe32(t + 8) & 0x1ffff;
        unsigned type = (c >> 10) & 63, actual = size, code = 1;
        if (type == 2) {
            assert(endpoint == 1 && size == 8 && (c & 64)); setup = ptr;
            if (!(setup >> 48)) { control_code = control(m, d, setup, 0, 0, &actual); }
        } else if (type == 3) {
            assert(endpoint == 1 && size == setup >> 48 && ((c >> 16) & 1) == !!(setup & 0x80));
            code = control(m, d, setup, memory(m, ptr, size), size, &actual);
            if (code == 1 && actual < size) { code = 13; }
        } else if (type == 4) {
            assert(endpoint == 1 && !size && (c & 32)); code = control_code;
            assert(((c >> 16) & 1) == (!(setup >> 48) || !(setup & 0x80)));
        } else if (d->hid) {
            unsigned k = endpoint == 5;
            assert(type == 1 && (endpoint == 3 || (endpoint == 5 && d->hid == 3)) && (c & 32));
            assert(size == (k ? 4u : 8u) && d->configured && !d->int_at[k]);
            d->int_at[k] = at; d->int_ptr[k] = ptr; d->int_size[k] = size;
            continue; /* modelHidReport answers */
        } else {
            assert(type == 1 && endpoint != 1 && (c & 32) && size && size <= 65536);
            assert((ptr & 65535) + size <= 65536); assert(d->configured);
            code = bulk(m, d, endpoint & 1, memory(m, ptr, size), size, &actual);
        }
        if (code == 255) { return; }
        if (code == 6 || code == 4) { ep->state = 2; transferEvent(m, slot, endpoint, at, code, size); return; }
        if ((c & 32) || (code == 13 && (c & 4))) {
            transferEvent(m, slot, endpoint, at, code, size - actual);
        }
    }
}
static uint32_t readReg(void* context, uint32_t offset)
{
    struct Model* m = context; assert(offset < sizeof(m->registers) && !(offset & 3));
    m->now++;
    return m->registers[offset / 4];
}
static void writeReg(void* context, uint32_t offset, uint32_t value)
{
    struct Model* m = context; assert(offset < sizeof(m->registers) && !(offset & 3));
    if (offset >= 0x440 && offset < 0x460) {
        assert(!(value & 2)); // Writing the observed PED back would disable the port.
        uint32_t* r = &m->registers[offset / 4]; *r &= ~(value & (0x7fu << 17));
        if (value & (1u << 9)) { *r |= 1u << 9; }
        if (value & 16) { if (*r & 1) {
            *r |= 2 | 1u << 21;
            if(m->event_base)emit(m,(uint64_t)((offset-0x440)/16+1)<<24,1u<<24,34u<<10);
        } }
        return;
    }
    m->registers[offset / 4] = value;
    if (offset == 0x40) {
        if (value & 2) { m->registers[0x40 / 4] = m->reset_stuck ? 2 : 0; }
        m->registers[0x44 / 4] = (value & 1) ? 0 : (m->halt_stuck ? 0 : 1);
        if (m->cnr_stuck) { m->registers[0x44 / 4] |= 1u << 11; }
    }
    if (offset == 0x5c) {
        m->command = (uint64_t)value << 32 | (m->registers[0x58 / 4] & ~63u);
        m->command_cycle = m->registers[0x58 / 4] & 1;
    }
    if (offset == 0x0634) {
        uint64_t erst = (uint64_t)value << 32 | m->registers[0x0630 / 4];
        uint8_t* p = memory(m, erst, 16); assert(usbLe32(p + 8) == 64);
        m->event_base = usbLe64(p);
    }
    if (offset == 0x063c) {
        uint64_t next = (uint64_t)value << 32 | (m->registers[0x0638 / 4] & ~15u);
        if (m->erdp && next != m->erdp) { assert(m->event_pending); m->event_pending--; }
        m->erdp = next;
    }
    if (offset == 0x0800) { commands(m); }
    else if (offset > 0x0800 && offset <= 0x0800 + 4 * MODEL_SLOTS) { transfers(m, (offset - 0x0800) / 4, value); }
}
static uint64_t address(void* context, const void* p, size_t n)
{
    struct Model* m = context;
    uintptr_t offset = (uintptr_t)p - (uintptr_t)m->host;
    if (m->mapping_bad || offset > sizeof(*m->host) || n > sizeof(*m->host) - offset) { return 0; }
    return BASE + offset;
}
static void publish(void* context, void* p, size_t n)
{
    struct Model* m = context;
    memcpy(memory(m, BASE + ((uintptr_t)p - (uintptr_t)m->host), n), p, n); m->publishes++;
}
static void acquire(void* context, void* p, size_t n)
{
    struct Model* m = context;
    memcpy(p, memory(m, BASE + ((uintptr_t)p - (uintptr_t)m->host), n), n); m->acquires++;
}
static uint64_t micros(void* context) { struct Model* m = context; return m->now; }
static void relax(void* context) {
    struct Model* m=context;m->relax_calls++;
    if(m->power_wait_active && m->freeze_power_clock)return;
    if(m->power_wait_active && m->slow_power_clock) {
        if(++m->slow_ticks>=32) {m->slow_ticks=0;m->now++;}
    } else m->now+=100;
}
struct UsbPlatform modelPlatform(struct Model* m)
{
    return (struct UsbPlatform){m, readReg, writeReg, address, publish, acquire, micros, relax, 4096};
}
void modelInit(struct Model* m, struct UsbHost* h)
{
    memset(m, 0, sizeof(*m)); m->host = h; m->memory = calloc(1, sizeof(*h)); assert(m->memory);
    m->registers[0] = 0x1000040; m->registers[1] = 2u << 24 | 8;
    m->registers[4] = 1; m->registers[5] = 0x0800; m->registers[6] = 0x0600;
    m->registers[0x44 / 4] = 1; m->registers[0x48 / 4] = 1; m->event_cycle = 1;
    for (unsigned p = 0; p < MODEL_DEVICES; p++) {
        m->dev[p].hub_power_good=50;m->dev[p].hub_ttt=2;m->dev[p].hub_ports=4;
        if (p >= 2 && p < 6) { m->dev[p].parent = 1; m->dev[p].hub_port = p - 1; }
        m->dev[p].port = p; m->dev[p].speed = 3; m->dev[p].block_bytes = 512; m->dev[p].blocks = 32768;
        /* Devices past the first six get their media when first used: keeps the open file count low. */
        for (unsigned l = 0; l < 16 && p < 6; l++) { m->dev[p].disk[l] = tmpfile(); assert(m->dev[p].disk[l]); }
    }
}
void modelDestroy(struct Model* m)
{
    for (unsigned p = 0; p < MODEL_DEVICES; p++) {
        for (unsigned l = 0; l < 16; l++) { if (m->dev[p].disk[l]) { fclose(m->dev[p].disk[l]); } }
    }
    free(m->memory);
}
void modelConnect(struct Model* m, unsigned port, int connect)
{
    assert(port < MODEL_DEVICES); m->dev[port].connected = connect; m->dev[port].phase = 0;
    m->dev[port].int_at[0] = m->dev[port].int_at[1] = 0;
    if(m->dev[port].parent) { m->dev[port].hub_changes|=1;m->dev[port].hub_enabled=0;return; }
    m->registers[(0x440 + 16 * port) / 4] = 1u << 17 | 1u << 9 | m->dev[port].speed << 10 | !!connect;
    if (m->event_base) { emit(m, (uint64_t)(port + 1) << 24, 1u << 24, 34u << 10); }
}

void modelPortChange(struct Model* m,unsigned port,uint32_t changes)
{
    assert(port<2);m->registers[(0x440+16*port)/4]|=changes;
    emit(m,(uint64_t)(port+1)<<24,1u<<24,34u<<10);
}

void modelHidReport(struct Model* m,unsigned device,unsigned k,const uint8_t* bytes,unsigned n,unsigned code)
{
    struct ModelDevice* d=&m->dev[device];
    assert(d->hid && k<2 && d->int_at[k] && n<=d->int_size[k]);
    memcpy(memory(m,d->int_ptr[k],n),bytes,n);
    uint64_t at=d->int_at[k];d->int_at[k]=0;
    if(code && code!=13)m->ep[d->slot][k?5:3].state=2;
    transferEvent(m,d->slot,k?5:3,at,code?code:n<d->int_size[k]?13:1,d->int_size[k]-n);
}
