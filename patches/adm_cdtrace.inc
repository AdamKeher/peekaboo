/* ADM CD command trace (next-ten #5) - see patches/series/1690-cdtrace-bus-events.patch.
 *
 * Every Akiko (CD32) command, one record each, with emulated timestamps for the four points in
 * its life: accepted (its last byte and the checksum came in over TX DMA), executed (the drive
 * firmware ran it), replied (the whole reply went out over RX DMA into the guest's ring) and, for
 * a data read, the first unit (the first sector DMA'd to the guest). The reply bytes are kept,
 * and the units a command delivered - sectors for a data read, TOC entries for a TOC read - are
 * counted on it. A reply no command asked for (the media status, a play notification) gets a
 * record of its own, flagged unsolicited, with only the reply stamp.
 *
 * #included by sources/src/akiko.c after its state; everything runs on the emulation thread (the
 * hsync handler), so the stamps are the machine's own: the colour clock since power-on, the
 * frame (vsync_counter) and the beam. Akiko's drive is emulated once a line, at its end: the
 * stamps are line-granular, and a command runs in the same line its last byte came in. The ring is diagnostics, not machine state, and is not in
 * the save state. Only visible to the host through patches/link.T: adm_cdtrace_get,
 * adm_cdtrace_clear.
 */

#define ADM_CDTRACE_MAX 64
#define ADM_CDT_CHECKSUM 1    /* the checksum did not add up */
#define ADM_CDT_UNKNOWN 2     /* a command number the drive does not know */
#define ADM_CDT_UNSOLICITED 4 /* a reply no command asked for */
#define ADM_CDT_DATAREAD 8    /* a data read: units are sectors, the first unit is stamped */
#define ADM_CDT_TOC 16        /* a TOC read: units are TOC entries */

typedef struct {
	uae_u64 cck;   /* colour clocks since power-on; 0: not yet */
	uae_u32 frame; /* vsync_counter */
	uae_u16 vpos;
	uae_u16 hpos;
} adm_cdt_stamp_t; /* 16 bytes */

typedef struct {
	uae_u32 seq;       /* @0: from 1 */
	uae_u8 cmd;        /* @4: the command byte (an unsolicited reply: its first byte) */
	uae_u8 len;        /* @5: command bytes kept, the checksum included */
	uae_u8 reply_len;  /* @6: reply bytes kept, the checksum included: the first 16 */
	uae_u8 flags;      /* @7: ADM_CDT_* */
	uae_u16 units;     /* @8 */
	uae_u16 pad;       /* @10 */
	uae_u8 bytes[16];  /* @12 */
	uae_u8 reply[16];  /* @28 */
	uae_u32 pad2;      /* @44 */
	adm_cdt_stamp_t t[4]; /* @48: accepted, executed, replied, first unit */
} adm_cdtrace_t;      /* 112 bytes */

static adm_cdtrace_t adm_cdtrace_ring[ADM_CDTRACE_MAX];
static uae_u32 adm_cdtrace_seq;       /* records made */
static uae_u32 adm_cdtrace_cmd_seq;   /* the command being accepted / run */
static uae_u32 adm_cdtrace_reply_seq; /* the record whose reply is going out */
static uae_u32 adm_cdtrace_read_seq;  /* the data read sectors are counted on */
static uae_u32 adm_cdtrace_toc_seq;   /* the TOC read entries are counted on */
static int adm_cdtrace_in_exec;       /* inside cdrom_run_command_run() */
static int adm_cdtrace_toc_reply;     /* the reply being queued is a TOC entry */

static adm_cdtrace_t *adm_cdtrace_rec(uae_u32 seq)
{
	adm_cdtrace_t *r;
	if (!seq || adm_cdtrace_seq - seq >= ADM_CDTRACE_MAX)
		return NULL; /* none, or overwritten since */
	r = &adm_cdtrace_ring[(seq - 1) % ADM_CDTRACE_MAX];
	return r->seq == seq ? r : NULL;
}

static adm_cdtrace_t *adm_cdtrace_new(void)
{
	adm_cdtrace_t *r;
	adm_cdtrace_seq++;
	r = &adm_cdtrace_ring[(adm_cdtrace_seq - 1) % ADM_CDTRACE_MAX];
	memset(r, 0, sizeof(*r));
	r->seq = adm_cdtrace_seq;
	return r;
}

static void adm_cdtrace_stamp(adm_cdt_stamp_t *t)
{
	extern uae_u32 vsync_counter;
	t->cck = (uae_u64)(get_cycles() / CYCLE_UNIT);
	if (!t->cck)
		t->cck = 1; /* 0 means "not yet" */
	t->frame = vsync_counter;
	t->vpos = (uae_u16)vpos;
	t->hpos = (uae_u16)current_hpos();
}

/* cdrom_add_command_byte(): the command is complete (len bytes, the checksum included). */
static void adm_cdtrace_accepted(const uae_u8 *buf, int len, int flags)
{
	adm_cdtrace_t *r = adm_cdtrace_new();
	if (len > 16)
		len = 16;
	if (len < 1)
		len = 1;
	memcpy(r->bytes, buf, len);
	r->cmd = buf[0];
	r->len = (uae_u8)len;
	r->flags = (uae_u8)flags;
	adm_cdtrace_stamp(&r->t[0]);
	adm_cdtrace_cmd_seq = r->seq;
}

/* cdrom_run_command_run(): the drive runs it. */
static void adm_cdtrace_exec_begin(void)
{
	adm_cdtrace_t *r = adm_cdtrace_rec(adm_cdtrace_cmd_seq);
	adm_cdtrace_in_exec = 1;
	if (!r)
		return;
	adm_cdtrace_stamp(&r->t[1]);
	if ((r->cmd & 0x0f) == 4 && r->len > 8 && (r->bytes[7] & 0x80)) {
		r->flags |= ADM_CDT_DATAREAD;
		adm_cdtrace_read_seq = r->seq;
	}
}

static void adm_cdtrace_exec_end(void)
{
	adm_cdtrace_t *r = adm_cdtrace_rec(adm_cdtrace_cmd_seq);
	adm_cdtrace_in_exec = 0;
	/* A play from before the first track (a seek position under 2 seconds) reads the TOC,
	 * an entry a frame from akiko_handler(). */
	if (r && (r->cmd & 0x0f) == 4 && !(r->flags & ADM_CDT_DATAREAD) && cdrom_toc_counter == 0) {
		r->flags |= ADM_CDT_TOC;
		adm_cdtrace_toc_seq = r->seq;
	}
}

/* cdrom_start_return_data(): a reply of len bytes is queued in cdrom_result_buffer. */
static void adm_cdtrace_reply_queued(const uae_u8 *buf, int len)
{
	adm_cdtrace_t *r;
	if (adm_cdtrace_toc_reply) {
		adm_cdtrace_toc_reply = 0;
		r = adm_cdtrace_rec(adm_cdtrace_toc_seq);
		if (r && r->units < 0xffff)
			r->units++;
		adm_cdtrace_reply_seq = 0; /* one per frame: counted, not traced one by one */
		return;
	}
	if (adm_cdtrace_in_exec) {
		r = adm_cdtrace_rec(adm_cdtrace_cmd_seq);
	} else {
		r = adm_cdtrace_new();
		r->cmd = buf[0];
		r->flags = ADM_CDT_UNSOLICITED;
	}
	if (!r) {
		adm_cdtrace_reply_seq = 0;
		return;
	}
	if (len > 16)
		len = 16;
	memcpy(r->reply, buf, len);
	r->reply_len = (uae_u8)len;
	adm_cdtrace_reply_seq = r->seq;
}

/* cdrom_return_data(): the whole reply is in the guest's ring. */
static void adm_cdtrace_reply_done(void)
{
	adm_cdtrace_t *r = adm_cdtrace_rec(adm_cdtrace_reply_seq);
	adm_cdtrace_reply_seq = 0;
	if (r && !r->t[2].cck)
		adm_cdtrace_stamp(&r->t[2]);
}

/* cdrom_run_read(): a sector went to the guest. */
static void adm_cdtrace_unit(void)
{
	adm_cdtrace_t *r = adm_cdtrace_rec(adm_cdtrace_read_seq);
	if (!r)
		return;
	if (!r->t[3].cck)
		adm_cdtrace_stamp(&r->t[3]);
	if (r->units < 0xffff)
		r->units++;
}

/* The newest records, oldest first, up to max. Returns how many. */
int adm_cdtrace_get(adm_cdtrace_t *out, int max)
{
	uae_u32 n = adm_cdtrace_seq < ADM_CDTRACE_MAX ? adm_cdtrace_seq : ADM_CDTRACE_MAX;
	uae_u32 i, first;
	int got = 0;
	if (!out || max <= 0)
		return 0;
	if (n > (uae_u32)max)
		n = (uae_u32)max;
	first = adm_cdtrace_seq - n + 1;
	for (i = 0; i < n; i++) {
		const adm_cdtrace_t *r = &adm_cdtrace_ring[(first + i - 1) % ADM_CDTRACE_MAX];
		if (r->seq == first + i) /* not cleared */
			out[got++] = *r;
	}
	return got;
}

void adm_cdtrace_clear(void)
{
	/* The sequence goes on, so a reader's "seen up to" stays meaningful. */
	memset(adm_cdtrace_ring, 0, sizeof(adm_cdtrace_ring));
	adm_cdtrace_cmd_seq = adm_cdtrace_reply_seq = adm_cdtrace_read_seq = adm_cdtrace_toc_seq = 0;
	adm_cdtrace_seq += ADM_CDTRACE_MAX; /* nothing old reads back as current */
}
