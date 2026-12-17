/* ADM fault injection (next-ten #3) - see patches/series/1680-fault-injection.patch.
 *
 * Two kinds of fault, both armed by the host:
 *
 * Bus errors on an address range, for CPU accesses only: data reads, data writes and
 * instruction fetches, each chosen per range. This file is #included by sources/src/memory.c
 * before memory_get_longi(); every CPU access in every CPU loop goes through
 * memory_get_{long,word,byte}{,i} and memory_put_{long,word,byte} (the cycle-exact paths reach
 * them through wait_cpu_cycle_read/write), so those are the hooks. A hit raises the CPU's bus
 * error the way UAE raises any other: hardware_exception2(), which on a cycle-exact or
 * prefetch-exact 68000/010 sets hardware_bus_error for the generated code to take after the
 * access, and elsewhere THROWs to the CPU loop. DMA (the blitter, the copper, disk DMA) never
 * comes this way and is never faulted. The loops that fetch through a direct pointer (68000 and
 * 68020 not prefetch-exact) are faulted at the opcode fetch instead, by adm_fault_bus_fetch()
 * called from newcpu.c's adm_loop_count().
 *
 * Only accesses the CPU makes while it runs are faulted: adm_cc_in_run (custom.c, set around
 * m68k_go) and, for data, adm_rev_in_insn (newcpu.c, set while an instruction's own code runs).
 * A debugger read from the host between frames, the exception vector fetch and the frame the
 * bus error itself pushes are not.
 *
 * Seeded floppy faults on the DMA paths (disk.c): a word disk DMA delivers to memory gets one
 * bit flipped (corrupt), a sync mark is lost (nosync: its last bit is read wrong, so neither the
 * word sync nor a reader that looks for the mark in unsynced data - Kickstart 1.x's trackdisk -
 * finds it; a mark is the DSKSYNC value or AmigaDOS's $4489), a DMA write does not land on the
 * disk (dropwrite: the track reads back as it was, as on a write-protected disk). Each rule has a
 * rate per million events, an optional drive, cylinder range and side; one xorshift generator,
 * seeded by the host, decides every event a rule covers, so a seed gives the same faults in the
 * same run. Its state is saved in the ADFI chunk, so frame-history rewind and reverse execution
 * replay the same faults.
 *
 * The tables are the host's: adm_fault_bus_set / adm_fault_disk_set replace them whole. Only
 * visible to the host through patches/link.T.
 */

#define ADM_FAULT_BUS_MAX 32
#define ADM_FAULT_DISK_MAX 16
#define ADM_FAULT_READ 1
#define ADM_FAULT_WRITE 2
#define ADM_FAULT_FETCH 4
#define ADM_FAULT_DISK_CORRUPT 1
#define ADM_FAULT_DISK_NOSYNC 2
#define ADM_FAULT_DISK_DROPWRITE 3

/* Must match adm::AmigaEmulator::BusFault (src/core/AmigaEmulator.h): 16 bytes. */
typedef struct
{
	uae_u32 start; /* first faulting byte */
	uae_u32 end;   /* one past the last */
	uae_u32 kinds; /* ADM_FAULT_READ | ADM_FAULT_WRITE | ADM_FAULT_FETCH */
	uae_u32 hits;  /* counted by the core; ignored by adm_fault_bus_set */
} adm_fault_bus_t;

/* Must match adm::AmigaEmulator::DiskFault: 28 bytes. */
typedef struct
{
	uae_s32 drive;  /* 0-3, -1 any */
	uae_u32 kind;   /* ADM_FAULT_DISK_* */
	uae_u32 rate;   /* events in a million that fault; 1000000 = every one */
	uae_s32 cyl_lo; /* -1 = from cylinder 0 */
	uae_s32 cyl_hi; /* -1 = to the last */
	uae_s32 side;   /* 0, 1, -1 either */
	uae_u32 hits;   /* counted by the core; ignored by adm_fault_disk_set */
} adm_fault_disk_t;

int adm_fault_bus_count = 0;  /* read first by every hook: one not-taken branch when unarmed */
int adm_fault_disk_count = 0;
static adm_fault_bus_t adm_fault_bus_table[ADM_FAULT_BUS_MAX];
static adm_fault_disk_t adm_fault_disk_table[ADM_FAULT_DISK_MAX];
static uae_u64 adm_fault_rng = 0x9e3779b97f4a7c15ULL;
/* the last bus error raised: address, PC of the instruction, kind, and how many in all */
static uae_u32 adm_fault_last_addr, adm_fault_last_pc, adm_fault_last_kind, adm_fault_bus_total;
static int adm_fault_injecting; /* the next bus error is one of ours (adm_bus_event takes it) */

extern int adm_cc_in_run;   /* custom.c */
extern int adm_rev_in_insn; /* newcpu.c */

void adm_fault_bus_set(const adm_fault_bus_t *entries, int count)
{
	int i, n = 0;
	if (!entries || count <= 0) {
		adm_fault_bus_count = 0;
		return;
	}
	if (count > ADM_FAULT_BUS_MAX)
		count = ADM_FAULT_BUS_MAX;
	for (i = 0; i < count; i++) {
		if (entries[i].end <= entries[i].start || !(entries[i].kinds & 7))
			continue;
		adm_fault_bus_table[n] = entries[i];
		adm_fault_bus_table[n].hits = 0;
		n++;
	}
	adm_fault_bus_total = 0;
	adm_fault_bus_count = n;
}

/* The table as armed, with each range's hits; returns how many. */
int adm_fault_bus_get(adm_fault_bus_t *out, int max)
{
	int i, n = adm_fault_bus_count < max ? adm_fault_bus_count : max;
	for (i = 0; i < n; i++)
		out[i] = adm_fault_bus_table[i];
	return n;
}

/* out[0] address, [1] PC, [2] kind (ADM_FAULT_*), [3] bus errors raised since the table was set */
void adm_fault_bus_last(uae_u32 *out)
{
	out[0] = adm_fault_last_addr;
	out[1] = adm_fault_last_pc;
	out[2] = adm_fault_last_kind;
	out[3] = adm_fault_bus_total;
}

static int adm_fault_bus_match(uaecptr addr, int width, uae_u32 kind)
{
	int i;
	uae_u32 as = (uae_u32)addr, ae = (uae_u32)addr + (uae_u32)width;
	for (i = 0; i < adm_fault_bus_count; i++) {
		adm_fault_bus_t *e = &adm_fault_bus_table[i];
		if (!(e->kinds & kind) || ae <= e->start || as >= e->end)
			continue;
		e->hits++;
		adm_fault_bus_total++;
		adm_fault_last_addr = as;
		adm_fault_last_pc = (uae_u32)regs.instruction_pc;
		adm_fault_last_kind = kind;
		return 1;
	}
	return 0;
}

/* The hooks in memory_get_* / memory_put_*. size is sz_byte/sz_word/sz_long. Returns only when
 * no bus error was raised, or when the CPU takes it after the access (68000/010 exact). */
static int adm_fault_bus_data(uaecptr addr, int size, uae_u32 kind, uae_u32 v)
{
	if (!adm_cc_in_run || !adm_rev_in_insn)
		return 0;
	if (!adm_fault_bus_match(addr, 1 << size, kind))
		return 0;
	adm_fault_injecting = 1;
	hardware_exception2(addr, v, kind == ADM_FAULT_READ, false, size);
	return 1;
}

static int adm_fault_bus_ifetch(uaecptr addr, int size)
{
	if (!adm_cc_in_run)
		return 0;
	if (!adm_fault_bus_match(addr, 1 << size, ADM_FAULT_FETCH))
		return 0;
	adm_fault_injecting = 1;
	hardware_exception2(addr, 0, true, true, size);
	return 1;
}

/* --- bus events (next-ten #5, patch 1690) ---------------------------------------------------
 *
 * Every bus error the CPU is given - one of ours or the machine's own (a missing board, a
 * configuration that faults unmapped space) - from hardware_exception2(), UAE's common entry for
 * them, kept in a ring for the host's bus events. Read by sequence like the interrupt events:
 * adm_get_bus_events_since(). */

typedef struct {
	uae_u32 addr;    /* @0 */
	uae_u32 pc;      /* @4: the instruction (regs.instruction_pc) */
	uae_u8 access;   /* @8: ADM_FAULT_READ / WRITE / FETCH */
	uae_u8 size;     /* @9: bytes, 1 2 or 4 (0: another size) */
	uae_u8 injected; /* @10: raised by a fault rule */
	uae_u8 pad;      /* @11 */
	uae_u16 vpos;    /* @12 */
	uae_u16 hpos;    /* @14 */
	uae_u32 frame;   /* @16: vsync_counter */
	uae_u32 cycle;   /* @20: colour clocks since power-on, the low 32 bits */
} adm_bus_event_t;  /* 24 bytes */

#define ADM_BUS_EVENTS_MAX 256
static adm_bus_event_t adm_bus_events[ADM_BUS_EVENTS_MAX];
static uae_u32 adm_bus_event_pos;

void adm_bus_event(uaecptr addr, bool read, bool ins, int size)
{
	extern uae_u32 vsync_counter;
	adm_bus_event_t *e = &adm_bus_events[adm_bus_event_pos % ADM_BUS_EVENTS_MAX];
	e->addr = (uae_u32)addr;
	e->pc = (uae_u32)regs.instruction_pc;
	e->access = ins ? ADM_FAULT_FETCH : read ? ADM_FAULT_READ : ADM_FAULT_WRITE;
	e->size = size == sz_byte ? 1 : size == sz_word ? 2 : size == sz_long ? 4 : 0;
	e->injected = (uae_u8)(adm_fault_injecting != 0);
	e->pad = 0;
	e->vpos = (uae_u16)vpos;
	e->hpos = (uae_u16)current_hpos();
	e->frame = vsync_counter;
	e->cycle = (uae_u32)(get_cycles() / CYCLE_UNIT);
	adm_fault_injecting = 0;
	adm_bus_event_pos++;
}

/* The events after sequence `since` (0: from the oldest kept), up to max_count, oldest first.
 * pos_out: the sequence to ask from next time; lost: events that were overwritten or did not
 * fit. */
int adm_get_bus_events_since(uae_u32 since, void *buf, int max_count, uae_u32 *pos_out,
	uae_u32 *lost)
{
	uae_u32 pos = adm_bus_event_pos;
	uae_u32 from = since > pos ? 0 : since;
	uae_u32 dropped = 0, n, i;
	if (pos - from > ADM_BUS_EVENTS_MAX) {
		dropped = (pos - from) - ADM_BUS_EVENTS_MAX;
		from = pos - ADM_BUS_EVENTS_MAX;
	}
	n = pos - from;
	if (max_count >= 0 && n > (uae_u32)max_count) {
		dropped += n - (uae_u32)max_count;
		from = pos - (uae_u32)max_count;
		n = (uae_u32)max_count;
	}
	for (i = 0; i < n && buf; i++)
		((adm_bus_event_t *)buf)[i] = adm_bus_events[(from + i) % ADM_BUS_EVENTS_MAX];
	if (pos_out)
		*pos_out = pos;
	if (lost)
		*lost = dropped;
	return buf ? (int)n : 0;
}

/* newcpu.c adm_loop_count(), before an instruction is counted: the loops whose opcode fetch reads
 * memory through a pointer and never comes to memory_get_wordi. */
void adm_fault_bus_fetch(uaecptr pc)
{
	if (currprefs.cpu_model <= 68010 && currprefs.cpu_compatible)
		return; /* the exact 68000/010 fetch through memory_get_wordi */
	adm_fault_bus_ifetch(pc, sz_word);
}

/* --- floppy ------------------------------------------------------------------------------ */

void adm_fault_disk_set(const adm_fault_disk_t *entries, int count, uae_u64 seed)
{
	int i;
	adm_fault_rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
	if (!entries || count <= 0) {
		adm_fault_disk_count = 0;
		return;
	}
	if (count > ADM_FAULT_DISK_MAX)
		count = ADM_FAULT_DISK_MAX;
	for (i = 0; i < count; i++) {
		adm_fault_disk_table[i] = entries[i];
		adm_fault_disk_table[i].hits = 0;
	}
	adm_fault_disk_count = count;
}

int adm_fault_disk_get(adm_fault_disk_t *out, int max)
{
	int i, n = adm_fault_disk_count < max ? adm_fault_disk_count : max;
	for (i = 0; i < n; i++)
		out[i] = adm_fault_disk_table[i];
	return n;
}

static uae_u64 adm_fault_next(void)
{
	/* xorshift64* */
	adm_fault_rng ^= adm_fault_rng >> 12;
	adm_fault_rng ^= adm_fault_rng << 25;
	adm_fault_rng ^= adm_fault_rng >> 27;
	return adm_fault_rng * 0x2545f4914f6cdd1dULL;
}

/* Every event a rule covers draws from the generator, faulting or not, so the faults a seed gives
 * do not depend on the rates of the other rules. Returns the generator's draw + 1 on a fault. */
static uae_u64 adm_fault_disk_event(int drive, int cyl, int side, uae_u32 kind)
{
	int i;
	for (i = 0; i < adm_fault_disk_count; i++) {
		adm_fault_disk_t *e = &adm_fault_disk_table[i];
		uae_u64 r;
		if (e->kind != kind)
			continue;
		if (e->drive >= 0 && e->drive != drive)
			continue;
		if (e->cyl_lo >= 0 && cyl < e->cyl_lo)
			continue;
		if (e->cyl_hi >= 0 && cyl > e->cyl_hi)
			continue;
		if (e->side >= 0 && e->side != side)
			continue;
		r = adm_fault_next();
		if (e->rate >= 1000000 || (r >> 11) % 1000000 < e->rate) {
			e->hits++;
			return r | 1;
		}
		return 0;
	}
	return 0;
}

/* disk.c: a word disk DMA is about to deliver */
uae_u16 adm_fault_disk_word(int drive, int cyl, int side, uae_u16 w)
{
	uae_u64 r;
	if (!adm_fault_disk_count)
		return w;
	r = adm_fault_disk_event(drive, cyl, side, ADM_FAULT_DISK_CORRUPT);
	if (r)
		w ^= (uae_u16)(1u << ((r >> 40) & 15));
	return w;
}

/* disk.c: a sync mark went past; 1 = lose it */
int adm_fault_disk_nosync(int drive, int cyl, int side)
{
	if (!adm_fault_disk_count)
		return 0;
	return adm_fault_disk_event(drive, cyl, side, ADM_FAULT_DISK_NOSYNC) != 0;
}

/* disk.c drive_write_data(): 1 = the write does not land */
int adm_fault_disk_dropwrite(int drive, int cyl, int side)
{
	if (!adm_fault_disk_count)
		return 0;
	return adm_fault_disk_event(drive, cyl, side, ADM_FAULT_DISK_DROPWRITE) != 0;
}

/* The ADFI chunk (savestate.c): the generator, which is machine state - the rules are not. */
uae_u8 *save_fault_adm(size_t *len, uae_u8 *dstptr)
{
	uae_u8 *dstbak, *dst;
	if (dstptr)
		dstbak = dst = dstptr;
	else
		dstbak = dst = xmalloc(uae_u8, 16);
	save_u32(1);
	save_u64(adm_fault_rng);
	*len = dst - dstbak;
	return dstbak;
}

uae_u8 *restore_fault_adm(uae_u8 *src)
{
	if (restore_u32() != 1)
		return src;
	adm_fault_rng = restore_u64();
	return src;
}
