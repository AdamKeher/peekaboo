/* ADM CPU test mode (next-ten #6) - see patches/series/1700-cpu-test-mode.patch.
 *
 * Runs single 68000 instructions against a flat 16 MB address space, for a conformance corpus
 * (the SingleStepTests 680x0 tests: registers, the prefetch queue and RAM bytes in; one
 * instruction; registers, prefetch and RAM out). adm_cputest_begin() swaps every memory bank
 * for a test bank over a 16 MB buffer and saves the CPU's registers; adm_cputest_run() sets the
 * registers and the bytes, calls the opcode's handler from the CPU table in use and reads
 * everything back; adm_cputest_end() puts the banks and the registers back.
 *
 * Only the 68000 prefetch table (cpuemu_11: a 68000, "compatible", not cycle-exact) can be
 * tested this way: the cycle-exact table waits for the chip bus, which runs the chipset. The
 * two are generated from the same instruction descriptions, so flags, results, prefetch and
 * exception frames are the same code. Cycle counts come from the handler's return value, which
 * leaves out exception processing.
 *
 * #included by sources/src/newcpu.c at its end. While the mode is on, cpu_halt() (a double bus
 * fault) and cpureset() (the RESET instruction) only record that they were reached: neither
 * may halt or reset the real machine. The machine must not run frames meanwhile.
 * Only visible to the host through patches/link.T.
 */

#define ADM_CT_SIZE 0x1000000u
#define ADM_CT_MASK 0x00ffffffu
#define ADM_CT_DIRTY_MAX 65536

#define ADM_CT_HALTED 1   /* the CPU halted (a double bus fault) */
#define ADM_CT_RESET 2    /* the RESET instruction ran (the machine was not reset) */
#define ADM_CT_THROWN 4   /* the handler threw a bus/address error to the run loop */

typedef struct {
	uae_u32 d[8];        /* @0 */
	uae_u32 a[7];        /* @32 */
	uae_u32 usp, ssp;    /* @60 */
	uae_u32 pc;          /* @68: the instruction's address (in) / the next one's (out) */
	uae_u16 sr;          /* @72 */
	uae_u16 pad;         /* @74 */
	uae_u16 prefetch[2]; /* @76: IR and IRC */
	uae_u32 cycles;      /* @80: out, 68000 clocks the handler reports */
	uae_u32 flags;       /* @84: out, ADM_CT_* */
} adm_cputest_state_t;  /* 88 bytes */

int adm_cputest_active;
int adm_cputest_events; /* ADM_CT_HALTED / ADM_CT_RESET, set by the hooks */

static uae_u8 *adm_ct_mem;
static addrbank *adm_ct_saved_banks[MEMORY_BANKS];
static struct regstruct adm_ct_saved_regs;
static uae_u32 adm_ct_dirty[ADM_CT_DIRTY_MAX];
static int adm_ct_ndirty;
static int adm_ct_dirty_overflow;

static void adm_ct_touch(uae_u32 a)
{
	if (adm_ct_ndirty < ADM_CT_DIRTY_MAX)
		adm_ct_dirty[adm_ct_ndirty++] = a;
	else
		adm_ct_dirty_overflow = 1;
}

static uae_u32 adm_ct_b(uaecptr a)
{
	return adm_ct_mem[a & ADM_CT_MASK];
}

static void adm_ct_pb(uaecptr a, uae_u32 v)
{
	a &= ADM_CT_MASK;
	adm_ct_mem[a] = (uae_u8)v;
	adm_ct_touch(a);
}

static uae_u32 REGPARAM2 adm_ct_lget(uaecptr a)
{
	return (adm_ct_b(a) << 24) | (adm_ct_b(a + 1) << 16) | (adm_ct_b(a + 2) << 8) | adm_ct_b(a + 3);
}
static uae_u32 REGPARAM2 adm_ct_wget(uaecptr a)
{
	return (adm_ct_b(a) << 8) | adm_ct_b(a + 1);
}
static uae_u32 REGPARAM2 adm_ct_bget(uaecptr a)
{
	return adm_ct_b(a);
}
static void REGPARAM2 adm_ct_lput(uaecptr a, uae_u32 v)
{
	adm_ct_pb(a, v >> 24);
	adm_ct_pb(a + 1, v >> 16);
	adm_ct_pb(a + 2, v >> 8);
	adm_ct_pb(a + 3, v);
}
static void REGPARAM2 adm_ct_wput(uaecptr a, uae_u32 v)
{
	adm_ct_pb(a, v >> 8);
	adm_ct_pb(a + 1, v);
}
static void REGPARAM2 adm_ct_bput(uaecptr a, uae_u32 v)
{
	adm_ct_pb(a, v);
}
static uae_u8 *REGPARAM2 adm_ct_xlate(uaecptr a)
{
	return adm_ct_mem + (a & ADM_CT_MASK);
}
static int REGPARAM2 adm_ct_check(uaecptr a, uae_u32 size)
{
	return ((a & ADM_CT_MASK) + size) <= ADM_CT_SIZE;
}

static addrbank adm_ct_bank = {
	adm_ct_lget, adm_ct_wget, adm_ct_bget,
	adm_ct_lput, adm_ct_wput, adm_ct_bput,
	adm_ct_xlate, adm_ct_check, NULL, _T("cputest"), _T("CPU test memory"),
	adm_ct_lget, adm_ct_wget,
	ABFLAG_RAM, 0, 0
};

static void adm_ct_clear_dirty(void)
{
	int i;
	if (adm_ct_dirty_overflow) {
		memset(adm_ct_mem, 0, ADM_CT_SIZE + 16);
	} else {
		for (i = 0; i < adm_ct_ndirty; i++)
			adm_ct_mem[adm_ct_dirty[i]] = 0;
	}
	adm_ct_ndirty = 0;
	adm_ct_dirty_overflow = 0;
}

/* 1: the mode is on. 0: this CPU table cannot be tested (not a 68000 with the prefetch table),
 * -1: no memory. */
int adm_cputest_begin(void)
{
	int i;
	if (adm_cputest_active)
		return 1;
	if (currprefs.cpu_model != 68000 || !currprefs.cpu_compatible || currprefs.cpu_cycle_exact ||
		currprefs.cpu_memory_cycle_exact)
		return 0;
	adm_ct_mem = (uae_u8 *)calloc(1, ADM_CT_SIZE + 16);
	if (!adm_ct_mem)
		return -1;
	memcpy(adm_ct_saved_banks, mem_banks, sizeof(adm_ct_saved_banks));
	adm_ct_saved_regs = regs;
	for (i = 0; i < MEMORY_BANKS; i++)
		mem_banks[i] = &adm_ct_bank;
	adm_ct_ndirty = 0;
	adm_ct_dirty_overflow = 0;
	adm_cputest_active = 1;
	return 1;
}

void adm_cputest_end(void)
{
	if (!adm_cputest_active)
		return;
	memcpy(mem_banks, adm_ct_saved_banks, sizeof(adm_ct_saved_banks));
	regs = adm_ct_saved_regs;
	free(adm_ct_mem);
	adm_ct_mem = NULL;
	adm_cputest_active = 0;
}

/* One instruction. ram: ram_n (address, byte) pairs to store first. read_addrs: read_n
 * addresses whose bytes come back in read_out once it has run. 0, or -1 with the mode off. */
int adm_cputest_run(adm_cputest_state_t *st, const uae_u32 *ram, int ram_n,
	const uae_u32 *read_addrs, uae_u8 *read_out, int read_n)
{
	int i;
	uae_u32 cycles = 0;
	if (!adm_cputest_active || !st)
		return -1;
	adm_ct_clear_dirty();
	for (i = 0; i < ram_n; i++)
		adm_ct_pb(ram[2 * i], ram[2 * i + 1]);

	for (i = 0; i < 8; i++)
		m68k_dreg(regs, i) = st->d[i];
	for (i = 0; i < 7; i++)
		m68k_areg(regs, i) = st->a[i];
	/* The status register field by field: MakeFromSR() would swap the stacks and raise trace
	 * and interrupt work for the run loop. */
	regs.sr = st->sr;
	regs.t1 = (st->sr >> 15) & 1;
	regs.t0 = (st->sr >> 14) & 1;
	regs.s = (st->sr >> 13) & 1;
	regs.m = 0;
	regs.intmask = (st->sr >> 8) & 7;
	SET_XFLG((st->sr >> 4) & 1);
	SET_NFLG((st->sr >> 3) & 1);
	SET_ZFLG((st->sr >> 2) & 1);
	SET_VFLG((st->sr >> 1) & 1);
	SET_CFLG(st->sr & 1);
	regs.usp = st->usp;
	regs.isp = st->ssp;
	m68k_areg(regs, 7) = regs.s ? st->ssp : st->usp;
	regs.spcflags = 0;
	regs.stopped = 0;
	regs.halted = 0;
	regs.loop_mode = 0;
	hardware_bus_error = 0;

	m68k_setpc(st->pc);
	regs.ir = st->prefetch[0];
	regs.irc = st->prefetch[1];
	regs.opcode = regs.ir;
	regs.ird = regs.ir;
	regs.instruction_pc = st->pc;
	adm_cputest_events = 0;
	st->flags = 0;

	TRY (prb) {
		cycles = (*cpufunctbl[regs.opcode])(regs.opcode) & 0xffff;
	} CATCH (prb) {
		st->flags |= ADM_CT_THROWN;
	} ENDTRY
	st->flags |= (uae_u32)adm_cputest_events;
	st->cycles = cycles / (CYCLE_UNIT / 2);

	MakeSR();
	st->sr = regs.sr;
	for (i = 0; i < 8; i++)
		st->d[i] = m68k_dreg(regs, i);
	for (i = 0; i < 7; i++)
		st->a[i] = m68k_areg(regs, i);
	if (regs.s) {
		st->ssp = m68k_areg(regs, 7);
		st->usp = regs.usp;
	} else {
		st->usp = m68k_areg(regs, 7);
		st->ssp = regs.isp;
	}
	st->pc = m68k_getpc();
	st->prefetch[0] = regs.ir;
	st->prefetch[1] = regs.irc;
	for (i = 0; i < read_n; i++)
		read_out[i] = (uae_u8)adm_ct_b(read_addrs[i]);
	regs.spcflags = 0;
	return 0;
}
