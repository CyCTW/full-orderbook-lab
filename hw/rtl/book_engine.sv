// Book engine (plan phase 3): normalized OMD-C order events -> top-N
// price-level snapshots. The RTL of hwmodel::BookEngine
// (include/obl/hwmodel/book_engine.hpp), which specifies every rule and
// output; this file only adds structure and timing.
//
// No order queues: per book side and tick, the total quantity and the order
// count (a price-volume book built from the order-level feed).
//
// Storage
//   sec_mem    SecurityCode -> {valid, slot}                         2^17 words
//   slot regs  slot -> {valid, SecurityCode, spread table, channel}
//   band regs  8 spread tables x 16 bands (price <-> tick)
//   tab0/tab1  order table, 2^BB_MAX buckets x 4 ways; the stash in registers
//   cache_mem  per book (slot, odd): top-N levels of both sides {tick, price,
//              qty, count} -- exactly the last published state
//   lad_mem    per book side and tick: {qty, count}
//   l0_mem     per book side, 64 ticks per word: level non-empty
//   l1_mem     per book side: L0 word non-empty. Clearing a book zeroes only
//              its L1 words; L0 words and levels behind a zero bit are stale
//              and read as empty (lazy clear).
//
// One event at a time (in_ready while idle), so consecutive events on one
// order or book see each other's writes without forwarding:
//   order event  IDLE SEC LOOK DEC [INS | kicks] LVL LVL2 CACHE [RF0..RF3] PUB
// A level entering the top N goes into the cache directly; a cached level that
// empties while the cache is full is replaced by the next level found through
// the bitmaps (refill: the L0 word of the cache's worst tick, else the nearest
// L1 bit and its L0 word, then the ladder entry). A snapshot goes out when a
// book's cache or stale flag changed. The snapshot output has no
// backpressure (at most one record per cycle).
//
// Sequence Reset / DR / gaps / recovery ops walk the books (one per cycle,
// two when clearing) and emit snapshots in slot order. Clearing a slot
// increments its generation: order table entries carry the generation they
// were stored in and count only while it is current (no table scan). A quiet
// channel (between RECOVERY begin and live) publishes nothing; RECOVERY live
// publishes all its books. After reset the engine zeroes its memories (INIT,
// 2^17 cycles) before accepting configuration or events (idle low).

module book_engine
  import omdc_pkg::*;
#(
  parameter int CH_W   = 4,
  parameter int SLOT_W = 5,    // 2^SLOT_W slots, each a board-lot and an odd-lot book
  parameter int TB     = 15,   // tick bits (hwmodel Config::tick_bits)
  parameter int BB_MAX = 12,   // max bucket bits (cfg_bucket_bits <= BB_MAX)
  parameter int NSTASH = 16,
  parameter int DMAX   = 10    // max depth (1 <= cfg_depth <= DMAX)
) (
  input  logic                   clk,
  input  logic                   rst,
  // events (omdc_decode fields)
  input  logic                   in_valid,
  output logic                   in_ready,
  input  logic [3:0]             in_op,
  input  logic [CH_W-1:0]        in_ch,
  input  logic [31:0]            in_seq,
  input  logic [31:0]            in_sec,
  input  logic [63:0]            in_id,
  input  logic [31:0]            in_price,
  input  logic [31:0]            in_qty,
  input  logic [15:0]            in_side,
  input  logic [31:0]            in_aux,
  input  logic [63:0]            in_ts,
  // configuration (while idle)
  input  logic [3:0]             cfg_depth,
  input  logic [4:0]             cfg_bucket_bits,
  input  logic                   cfg_sec_we,
  input  logic [16:0]            cfg_sec_addr,
  input  logic                   cfg_sec_valid,
  input  logic [SLOT_W-1:0]      cfg_sec_slot,
  input  logic                   cfg_slot_we,
  input  logic [SLOT_W-1:0]      cfg_slot_idx,
  input  logic                   cfg_slot_valid,
  input  logic [16:0]            cfg_slot_sec,
  input  logic [2:0]             cfg_slot_tab,
  input  logic [CH_W-1:0]        cfg_slot_ch,
  input  logic                   cfg_band_we,
  input  logic [2:0]             cfg_band_tab,
  input  logic [3:0]             cfg_band_idx,
  input  logic                   cfg_band_valid,
  input  logic [31:0]            cfg_band_lo,
  input  logic [31:0]            cfg_band_upper,
  input  logic [31:0]            cfg_band_step,
  input  logic [31:0]            cfg_band_base,
  input  logic [32:0]            cfg_band_recip,
  // snapshots
  output logic                   snap_valid,
  output logic [SLOT_W-1:0]      snap_slot,
  output logic                   snap_odd,
  output logic [16:0]            snap_sec,
  output logic [CH_W-1:0]        snap_ch,
  output logic [31:0]            snap_seq,
  output logic [3:0]             snap_op,
  output logic                   snap_stale,
  output logic [63:0]            snap_ts,
  output logic [3:0]             snap_nb,
  output logic [3:0]             snap_na,
  output logic [DMAX*32-1:0]     snap_bid_price,
  output logic [DMAX*44-1:0]     snap_bid_qty,
  output logic [DMAX*20-1:0]     snap_bid_cnt,
  output logic [DMAX*32-1:0]     snap_ask_price,
  output logic [DMAX*44-1:0]     snap_ask_qty,
  output logic [DMAX*20-1:0]     snap_ask_cnt,
  output logic                   idle,
  // counters (hwmodel::Counters)
  output logic [31:0]            cnt_unsubscribed,
  output logic [31:0]            cnt_adds,
  output logic [31:0]            cnt_modifies,
  output logic [31:0]            cnt_deletes,
  output logic [31:0]            cnt_unknown_order,
  output logic [31:0]            cnt_duplicate_add,
  output logic [31:0]            cnt_side_mismatch,
  output logic [31:0]            cnt_bad_price,
  output logic [31:0]            cnt_market_orders,
  output logic [31:0]            cnt_table_full,
  output logic [31:0]            cnt_book_clears,
  output logic [31:0]            cnt_snapshots,
  output logic [31:0]            cnt_stash_used,
  output logic [31:0]            cnt_stash_high,
  output logic [31:0]            cnt_kicks,
  output logic [31:0]            cnt_busy_cycles   // cycles neither idle nor in INIT
);
  localparam int NSLOT   = 1 << SLOT_W;
  localparam int NBOOK   = 2 * NSLOT;
  localparam int BK_W    = SLOT_W + 1;         // book: {slot, odd}
  localparam int BS_W    = SLOT_W + 2;         // book side: {slot, odd, side}
  localparam int WI_W    = TB - 6;             // L0 word index bits
  localparam int L1W     = 1 << WI_W;          // L0 words per book side
  localparam int NBUCK   = 1 << BB_MAX;
  localparam int SI_W    = $clog2(NSTASH);
  localparam int MAXKICK = 16;                 // hwmodel kMaxKicks
  localparam int GEN_W   = 12;                 // hwmodel kGenBits
  localparam int NCHAN   = 1 << CH_W;

  // ---------------------------------------------------------------- types
  typedef struct packed {
    logic              valid;
    logic [16:0]       sec;
    logic              odd;
    logic [63:0]       id;
    logic [SLOT_W-1:0] slot;
    logic              side;    // 1 = offer
    logic              market;
    logic [TB-1:0]     tick;
    logic [31:0]       qty;
    logic [GEN_W-1:0]  gen;
  } ent_t;
  localparam int EW = $bits(ent_t);

  typedef struct packed {
    logic [TB-1:0] tick;
    logic [31:0]   price;
    logic [43:0]   qty;
    logic [19:0]   cnt;
  } lvl_t;

  typedef struct packed {
    logic [3:0]      n;
    lvl_t [DMAX-1:0] e;      // best first; entries >= n are zero
  } side_t;

  typedef struct packed {
    side_t bid;
    side_t ask;
  } cache_t;

  typedef enum logic [4:0] {
    S_INIT, S_IDLE, S_SEC, S_LOOK, S_DEC, S_INS, S_KICK, S_KRD, S_KCHK, S_LVL, S_LVL2, S_CACHE,
    S_RF0, S_RF1, S_RF1B, S_RF2, S_RF3, S_PUB, S_MB1, S_MB2, S_MB3
  } state_t;

  typedef enum logic [1:0] { MB_STALE, MB_CLEAR, MB_FORCE } mb_mode_t;

  // generations (per slot) and quiet channels
  logic [GEN_W-1:0]  slot_gen [NSLOT];
  logic              quiet [NCHAN];

  // ---------------------------------------------------------------- hashing (hwmodel h1 / h2)
  function automatic logic [31:0] fmix32(input logic [31:0] x0);
    logic [31:0] x;
    x = x0 ^ (x0 >> 16);
    x = x * 32'h85EBCA6B;
    x = x ^ (x >> 13);
    x = x * 32'hC2B2AE35;
    x = x ^ (x >> 16);
    return x;
  endfunction
  function automatic logic [31:0] hash_k(input logic [16:0] sec, input logic odd, input logic [63:0] id);
    return id[31:0] ^ id[63:32] ^ ({14'd0, sec, odd} * 32'h9E3779B1);
  endfunction
  function automatic logic [BB_MAX-1:0] bucket(input logic [31:0] k, input logic t, input logic [4:0] bb);
    logic [31:0] f;
    f = fmix32(t ? (k ^ 32'h5BD1E995) : k);
    f = f >> (6'd32 - {1'b0, bb});
    return f[BB_MAX-1:0];
  endfunction

  function automatic ent_t way(input logic [4*EW-1:0] bkt, input logic [1:0] w);
    return ent_t'(bkt[EW*w +: EW]);
  endfunction
  // an entry counts only while its generation is its slot's
  /* verilator lint_off UNUSEDSIGNAL */
  function automatic logic live(input ent_t x);
    return x.valid && x.gen == slot_gen[x.slot];
  endfunction
  /* verilator lint_on UNUSEDSIGNAL */
  function automatic logic [4*EW-1:0] put_way(input logic [4*EW-1:0] bkt, input logic [1:0] w, input ent_t x);
    logic [4*EW-1:0] r;
    r = bkt;
    r[EW*w +: EW] = x;
    return r;
  endfunction
  function automatic logic [1:0] first_free(input logic [4*EW-1:0] bkt);
    logic [1:0] r;
    r = '0;
    for (int w = 3; w >= 0; w--)
      if (!live(way(bkt, 2'(w)))) r = 2'(w);
    return r;
  endfunction
  function automatic logic [2:0] occupancy(input logic [4*EW-1:0] bkt);
    logic [2:0] r;
    r = '0;
    for (int w = 0; w < 4; w++) r = r + {2'd0, live(way(bkt, 2'(w)))};
    return r;
  endfunction

  function automatic logic better(input logic is_bid, input logic [TB-1:0] a, input logic [TB-1:0] b);
    return is_bid ? (a > b) : (a < b);
  endfunction

  // ---------------------------------------------------------------- configuration state
  logic              slot_valid [NSLOT];
  logic [16:0]       slot_sec   [NSLOT];
  logic [2:0]        slot_tab   [NSLOT];
  logic [CH_W-1:0]   slot_ch    [NSLOT];
  logic              band_valid [8][16];
  logic [31:0]       band_lo    [8][16];
  logic [31:0]       band_upper [8][16];
  logic [31:0]       band_step  [8][16];
  logic [31:0]       band_base  [8][16];
  logic [32:0]       band_recip [8][16];

  // price of a tick (hwmodel HwSpread::price_of): largest band k >= 1 whose
  // base is below the tick, else band 0
  function automatic logic [31:0] price_of(input logic [2:0] t, input logic [TB-1:0] tick);
    logic [3:0] b;
    logic [31:0] tk;
    tk = {{(32-TB){1'b0}}, tick};
    b = '0;
    for (int k = 1; k < 16; k++)
      if (band_valid[t][k] && band_base[t][k] < tk) b = 4'(k);
    return band_lo[t][b] + (tk - band_base[t][b]) * band_step[t][b];
  endfunction

  // ---------------------------------------------------------------- memories
  logic [BK_W-1:0]   sec_mem [1 << 17];   // {valid, slot}
  logic [BK_W-1:0]   sec_rd;
  logic [4*EW-1:0]   tab0 [NBUCK];
  logic [4*EW-1:0]   tab1 [NBUCK];
  logic [4*EW-1:0]   tab0_rd, tab1_rd;
  cache_t            cache_mem [NBOOK];
  cache_t            cache_rd;
  logic [63:0]       lad_mem [1 << (BS_W + TB)];
  logic [63:0]       lad_rd;
  logic [63:0]       l0_mem [1 << (BS_W + WI_W)];
  logic [63:0]       l0_rd;
  logic [L1W-1:0]    l1_mem [1 << BS_W];
  logic [L1W-1:0]    l1_rd;

  // stash
  ent_t              st_e  [NSTASH];
  logic [BB_MAX-1:0] st_h1 [NSTASH];
  logic [BB_MAX-1:0] st_h2 [NSTASH];

  // ---------------------------------------------------------------- event / work registers
  state_t            state;
  logic [17:0]       init_i;
  logic [3:0]        e_op;
  logic [CH_W-1:0]   e_ch;
  logic [31:0]       e_seq, e_sec, e_price, e_qty;
  logic [63:0]       e_id, e_ts;
  logic [15:0]       e_side;
  logic              e_odd;
  logic [BB_MAX-1:0] e_b0, e_b1;
  logic [SLOT_W-1:0] slot;
  logic [2:0]        tab;
  cache_t            old_c, cur_c;
  logic              stale [NBOOK];
  logic              stale_old, stale_new;
  // lookup result
  logic              hit;
  logic [1:0]        hit_t;      // 0 table 1, 1 table 2, 2 stash
  logic [1:0]        hit_w;
  logic [SI_W-1:0]   hit_s;
  ent_t              hit_e;
  logic [4*EW-1:0]   bk0, bk1;   // the event's buckets as read
  logic [2:0]        occ0_q, occ1_q;
  logic              st_room;
  logic [SI_W-1:0]   st_free_q;
  // price -> tick
  logic              pr_ok;
  logic [31:0]       pr_x, pr_step, pr_base;
  logic [32:0]       pr_recip;
  // level update
  logic              lv_side;
  logic [TB-1:0]     lv_tick;
  logic [43:0]       lv_dq_add, lv_dq_sub;
  logic [19:0]       lv_dc_add, lv_dc_sub;
  logic [31:0]       lv_price;
  logic              lv_go;      // a level update follows the order table work
  logic [43:0]       lv_nq_q;
  logic [19:0]       lv_nc_q;
  // kicks
  ent_t              kx;         // entry in hand
  logic              kt;         // the table it goes to next
  logic [BB_MAX-1:0] kb;         // its bucket there
  logic [4*EW-1:0]   kd;         // content of that bucket (S_KICK)
  logic [4:0]        kn;
  logic [31:0]       kick_ctr;
  // refill
  logic [L1W-1:0]    l1_cur;     // L1 of the side being updated (after the update)
  logic [TB-1:0]     rf_start;
  logic              rf_all;     // cache side empty: search from the best end
  logic [WI_W-1:0]   rf_word;
  logic [TB-1:0]     rf_tick;
  // book walk
  logic [BK_W-1:0]   mb_book;
  mb_mode_t          mb_mode;
  logic              mb_quiet;   // the channel goes quiet when the walk ends (RECOVERY begin)

  wire [BK_W-1:0] book  = {slot, e_odd};
  wire [3:0]      depth = cfg_depth;
  wire [4:0]      bbits = cfg_bucket_bits;
  wire [3:0]      depth_m1 = cfg_depth - 4'd1;

  function automatic logic picked(input logic [SLOT_W-1:0] s);
    return slot_valid[s] && (e_op == OP_DR || slot_ch[s] == e_ch);
  endfunction

  // ---------------------------------------------------------------- lookup (S_LOOK)
  logic            m_hit;
  logic [1:0]      m_t, m_w;
  logic [SI_W-1:0] m_s;
  ent_t            m_e;
  logic            st_free;
  logic [SI_W-1:0] st_free_i;
  always_comb begin
    ent_t x;
    m_hit = 1'b0;
    m_t = 2'd0;
    m_w = 2'd0;
    m_s = '0;
    m_e = '0;
    for (int t = 0; t < 2; t++)
      for (int w = 0; w < 4; w++) begin
        x = way(t == 0 ? tab0_rd : tab1_rd, 2'(w));
        if (!m_hit && live(x) && x.sec == e_sec[16:0] && x.odd == e_odd && x.id == e_id) begin
          m_hit = 1'b1;
          m_t = 2'(t);
          m_w = 2'(w);
          m_e = x;
        end
      end
    for (int i = 0; i < NSTASH; i++) begin
      x = st_e[i];
      if (!m_hit && live(x) && x.sec == e_sec[16:0] && x.odd == e_odd && x.id == e_id) begin
        m_hit = 1'b1;
        m_t = 2'd2;
        m_s = SI_W'(i);
        m_e = x;
      end
    end
    st_free = 1'b0;
    st_free_i = '0;
    for (int i = NSTASH - 1; i >= 0; i--)
      if (!live(st_e[i])) begin
        st_free = 1'b1;
        st_free_i = SI_W'(i);
      end
  end

  // price band of the event (S_LOOK): first band with price <= upper
  logic       b_found;
  logic [3:0] b_idx;
  always_comb begin
    b_found = 1'b0;
    b_idx = '0;
    for (int b = 15; b >= 0; b--)
      if (band_valid[tab][b] && $signed(e_price) <= $signed(band_upper[tab][b])) begin
        b_found = 1'b1;
        b_idx = 4'(b);
      end
  end
  wire b_range = b_found && band_valid[tab][0] && $signed(e_price) >= $signed(band_lo[tab][0]);

  // tick = base + (x * recip) >> 32, on the grid when q * step == x (S_DEC)
  /* verilator lint_off UNUSEDSIGNAL */
  wire [63:0] pr_prod = {32'd0, pr_x} * {31'd0, pr_recip};
  /* verilator lint_on UNUSEDSIGNAL */
  wire [31:0] pr_q    = pr_prod[63:32];
  wire [63:0] pr_back = {32'd0, pr_q} * {32'd0, pr_step};
  wire [31:0] pr_tick = pr_base + pr_q;
  wire        pr_good = pr_ok && pr_back == {32'd0, pr_x} && pr_tick < (32'd1 << TB);

  // stash entry refilling a freed way: lowest valid one whose bucket in table t is b
  function automatic logic [SI_W:0] drain_pick(input logic t, input logic [BB_MAX-1:0] b);
    logic [SI_W:0] r;
    r = '0;
    for (int i = NSTASH - 1; i >= 0; i--)
      if (live(st_e[i]) && (t ? st_h2[i] : st_h1[i]) == b) r = {1'b1, SI_W'(i)};
    return r;
  endfunction

  // ---------------------------------------------------------------- level update (S_LVL2)
  wire [BS_W-1:0] lv_bs     = {book, lv_side};
  wire            lv_wvalid = l1_rd[lv_tick[TB-1:6]];
  wire [63:0]     lv_word   = lv_wvalid ? l0_rd : 64'd0;
  wire            lv_valid  = lv_word[lv_tick[5:0]];
  wire [43:0]     lv_oq     = lv_valid ? lad_rd[63:20] : 44'd0;
  wire [19:0]     lv_oc     = lv_valid ? lad_rd[19:0] : 20'd0;
  wire [43:0]     lv_nq     = lv_oq + lv_dq_add - lv_dq_sub;
  wire [19:0]     lv_nc     = lv_oc + lv_dc_add - lv_dc_sub;
  wire [63:0]     lv_bit    = 64'd1 << lv_tick[5:0];
  wire [63:0]     lv_nword  = lv_nc != 20'd0 ? (lv_word | lv_bit) : (lv_word & ~lv_bit);
  logic [L1W-1:0] lv_nl1;
  always_comb begin
    lv_nl1 = l1_rd;
    lv_nl1[lv_tick[TB-1:6]] = lv_nword != 64'd0;
  end

  // ---------------------------------------------------------------- cache update (S_CACHE)
  side_t      cur_side;
  wire        is_bid = !lv_side;
  logic       ca_found;
  logic [3:0] ca_idx, ca_pos;
  side_t      ca_side;
  always_comb begin
    lvl_t nl;
    cur_side = lv_side ? cur_c.ask : cur_c.bid;
    ca_found = 1'b0;
    ca_idx = '0;
    for (int i = DMAX - 1; i >= 0; i--)
      if (4'(i) < cur_side.n && cur_side.e[i].tick == lv_tick) begin
        ca_found = 1'b1;
        ca_idx = 4'(i);
      end
    ca_pos = '0;
    for (int i = 0; i < DMAX; i++)
      if (4'(i) < cur_side.n && better(is_bid, cur_side.e[i].tick, lv_tick)) ca_pos = ca_pos + 4'd1;
    nl = '{tick: lv_tick, price: lv_price, qty: lv_nq_q, cnt: lv_nc_q};
    ca_side = cur_side;
    if (ca_found) begin
      if (lv_nc_q == 20'd0) begin  // level gone: close the gap
        for (int i = 0; i < DMAX - 1; i++)
          if (4'(i) >= ca_idx) ca_side.e[i] = cur_side.e[i + 1];
        ca_side.e[DMAX - 1] = '0;
        ca_side.n = cur_side.n - 4'd1;
      end else begin
        ca_side.e[ca_idx].qty = lv_nq_q;
        ca_side.e[ca_idx].cnt = lv_nc_q;
      end
    end else if (lv_nc_q != 20'd0 && (cur_side.n < depth || better(is_bid, lv_tick, cur_side.e[depth_m1].tick))) begin
      for (int i = 1; i < DMAX; i++)
        if (4'(i) > ca_pos) ca_side.e[i] = cur_side.e[i - 1];
      for (int i = 0; i < DMAX; i++) begin
        if (4'(i) == ca_pos) ca_side.e[i] = nl;
        if (4'(i) >= depth) ca_side.e[i] = '0;
      end
      ca_side.n = cur_side.n < depth ? cur_side.n + 4'd1 : depth;
    end
  end
  wire [3:0] ca_last = ca_side.n - 4'd1;
  // a cached level emptied while the cache was full: deeper levels may exist
  wire ca_refill = ca_found && lv_nc_q == 20'd0 && cur_side.n == depth;

  // ---------------------------------------------------------------- refill search
  // nearest set bit worse than `pos` (bids: lower, asks: higher), or the best set bit when `all`
  function automatic logic [6:0] near64(input logic [63:0] v, input logic [5:0] pos, input logic bid, input logic all);
    logic [6:0] r;  // {found, index}
    r = '0;
    if (bid) begin
      for (int i = 0; i < 64; i++)
        if (v[i] && (all || 6'(i) < pos)) r = {1'b1, 6'(i)};
    end else begin
      for (int i = 63; i >= 0; i--)
        if (v[i] && (all || 6'(i) > pos)) r = {1'b1, 6'(i)};
    end
    return r;
  endfunction
  function automatic logic [WI_W:0] near_l1(input logic [L1W-1:0] v, input logic [WI_W-1:0] pos, input logic bid,
                                            input logic all);
    logic [WI_W:0] r;
    r = '0;
    if (bid) begin
      for (int i = 0; i < L1W; i++)
        if (v[i] && (all || WI_W'(i) < pos)) r = {1'b1, WI_W'(i)};
    end else begin
      for (int i = L1W - 1; i >= 0; i--)
        if (v[i] && (all || WI_W'(i) > pos)) r = {1'b1, WI_W'(i)};
    end
    return r;
  endfunction
  wire [6:0]    rf_w0 = near64(l1_cur[rf_start[TB-1:6]] ? l0_rd : 64'd0, rf_start[5:0], is_bid, 1'b0);
  wire [WI_W:0] rf_l1 = near_l1(l1_cur, rf_start[TB-1:6], is_bid, rf_all);
  /* verilator lint_off UNUSEDSIGNAL */
  wire [6:0]    rf_w1 = near64(l0_rd, 6'd0, is_bid, 1'b1);  // the word is non-empty
  /* verilator lint_on UNUSEDSIGNAL */

  // ---------------------------------------------------------------- kicks
  wire [31:0]       kx_k    = hash_k(kx.sec, kx.odd, kx.id);
  wire [BB_MAX-1:0] kx_h1   = bucket(kx_k, 1'b0, bbits);
  wire [BB_MAX-1:0] kx_h2   = bucket(kx_k, 1'b1, bbits);
  wire [BB_MAX-1:0] kx_b    = kt ? kx_h2 : kx_h1;
  wire [4*EW-1:0]   kr      = kt ? tab1_rd : tab0_rd;   // S_KCHK: table kt, bucket kb
  wire              kr_free = occupancy(kr) != 3'd4;


  always_comb begin
    cnt_stash_used = '0;
    for (int i = 0; i < NSTASH; i++) cnt_stash_used = cnt_stash_used + {31'd0, live(st_e[i])};
  end

  assign in_ready = state == S_IDLE;
  assign idle = state == S_IDLE;

  // ---------------------------------------------------------------- memory ports
  logic                 tab0_we, tab1_we;
  logic [BB_MAX-1:0]    tab0_wa, tab1_wa, tab0_ra, tab1_ra;
  logic [4*EW-1:0]      tab0_wd, tab1_wd;
  logic                 cache_we;
  logic [BK_W-1:0]      cache_wa, cache_ra;
  cache_t               cache_wd;
  logic                 lad_we;
  logic [BS_W+TB-1:0]   lad_wa, lad_ra;
  logic [63:0]          lad_wd;
  logic                 l0_we;
  logic [BS_W+WI_W-1:0] l0_wa, l0_ra;
  logic [63:0]          l0_wd;
  logic                 l1_we;
  logic [BS_W-1:0]      l1_wa;
  logic [L1W-1:0]       l1_wd;

  always_ff @(posedge clk) begin
    if (state == S_INIT) sec_mem[init_i[16:0]] <= '0;
    else if (cfg_sec_we) sec_mem[cfg_sec_addr] <= {cfg_sec_valid, cfg_sec_slot};
    sec_rd <= sec_mem[in_sec[16:0]];
    if (tab0_we) tab0[tab0_wa] <= tab0_wd;
    if (tab1_we) tab1[tab1_wa] <= tab1_wd;
    tab0_rd <= tab0[tab0_ra];
    tab1_rd <= tab1[tab1_ra];
    if (cache_we) cache_mem[cache_wa] <= cache_wd;
    cache_rd <= cache_mem[cache_ra];
    if (lad_we) lad_mem[lad_wa] <= lad_wd;
    lad_rd <= lad_mem[lad_ra];
    if (l0_we) l0_mem[l0_wa] <= l0_wd;
    l0_rd <= l0_mem[l0_ra];
    if (l1_we) l1_mem[l1_wa] <= l1_wd;
    l1_rd <= l1_mem[lv_bs];
  end

  // read addresses, by state
  wire        in_odd = in_op == OP_ADD_ODD || in_op == OP_DELETE_ODD;
  wire [31:0] in_k   = hash_k(in_sec[16:0], in_odd, in_id);
  always_comb begin
    tab0_ra = e_b0;
    tab1_ra = e_b1;
    cache_ra = {sec_rd[SLOT_W-1:0], e_odd};
    lad_ra = {lv_bs, lv_tick};
    l0_ra = {lv_bs, lv_tick[TB-1:6]};
    case (state)
      S_KRD: begin
        tab0_ra = kx_b;
        tab1_ra = kx_b;
      end
      S_MB1: cache_ra = mb_book;
      S_RF0: l0_ra = {lv_bs, rf_start[TB-1:6]};
      S_RF1: l0_ra = {lv_bs, rf_l1[WI_W-1:0]};
      S_RF2: lad_ra = {lv_bs, rf_tick};
      default: ;
    endcase
  end

  // ---------------------------------------------------------------- main FSM
  task automatic emit(input logic [SLOT_W-1:0] s, input logic odd, input cache_t c, input logic st);
    snap_valid <= 1'b1;
    snap_slot <= s;
    snap_odd <= odd;
    snap_sec <= slot_sec[s];
    snap_ch <= e_ch;
    snap_seq <= e_seq;
    snap_op <= e_op;
    snap_stale <= st;
    snap_ts <= e_ts;
    snap_nb <= c.bid.n;
    snap_na <= c.ask.n;
    for (int i = 0; i < DMAX; i++) begin
      snap_bid_price[32*i +: 32] <= c.bid.e[i].price;
      snap_bid_qty[44*i +: 44] <= c.bid.e[i].qty;
      snap_bid_cnt[20*i +: 20] <= c.bid.e[i].cnt;
      snap_ask_price[32*i +: 32] <= c.ask.e[i].price;
      snap_ask_qty[44*i +: 44] <= c.ask.e[i].qty;
      snap_ask_cnt[20*i +: 20] <= c.ask.e[i].cnt;
    end
    cnt_snapshots <= cnt_snapshots + 32'd1;
  endtask

  task automatic stored();  // an Add stored its order
    cnt_adds <= cnt_adds + 32'd1;
    if (e_price == 32'd0) cnt_market_orders <= cnt_market_orders + 32'd1;
    state <= lv_go ? S_LVL : S_PUB;
  endtask

  task automatic mb_next();
    if (mb_book == BK_W'(NBOOK - 1)) begin
      if (mb_quiet) quiet[e_ch] <= 1'b1;
      state <= S_IDLE;
    end else begin
      mb_book <= mb_book + 1'b1;
      state <= S_MB1;
    end
  endtask

  always_ff @(posedge clk) begin
    tab0_we <= 1'b0;
    tab1_we <= 1'b0;
    cache_we <= 1'b0;
    lad_we <= 1'b0;
    l0_we <= 1'b0;
    l1_we <= 1'b0;
    snap_valid <= 1'b0;
    if (rst) begin
      state <= S_INIT;
      init_i <= '0;
      kick_ctr <= '0;
      for (int i = 0; i < NSLOT; i++) slot_valid[i] <= 1'b0;
      for (int t = 0; t < 8; t++)
        for (int b = 0; b < 16; b++) band_valid[t][b] <= 1'b0;
      for (int i = 0; i < NBOOK; i++) stale[i] <= 1'b0;
      for (int i = 0; i < NSTASH; i++) st_e[i].valid <= 1'b0;
      for (int i = 0; i < NSLOT; i++) slot_gen[i] <= '0;
      for (int i = 0; i < NCHAN; i++) quiet[i] <= 1'b0;
      {cnt_unsubscribed, cnt_adds, cnt_modifies, cnt_deletes, cnt_unknown_order, cnt_duplicate_add,
       cnt_side_mismatch, cnt_bad_price, cnt_market_orders, cnt_table_full, cnt_book_clears, cnt_snapshots,
       cnt_stash_high, cnt_kicks, cnt_busy_cycles} <= '0;
    end else begin
      // configuration
      if (cfg_slot_we) begin
        slot_valid[cfg_slot_idx] <= cfg_slot_valid;
        slot_sec[cfg_slot_idx] <= cfg_slot_sec;
        slot_tab[cfg_slot_idx] <= cfg_slot_tab;
        slot_ch[cfg_slot_idx] <= cfg_slot_ch;
      end
      if (cfg_band_we) begin
        band_valid[cfg_band_tab][cfg_band_idx] <= cfg_band_valid;
        band_lo[cfg_band_tab][cfg_band_idx] <= cfg_band_lo;
        band_upper[cfg_band_tab][cfg_band_idx] <= cfg_band_upper;
        band_step[cfg_band_tab][cfg_band_idx] <= cfg_band_step;
        band_base[cfg_band_tab][cfg_band_idx] <= cfg_band_base;
        band_recip[cfg_band_tab][cfg_band_idx] <= cfg_band_recip;
      end
      if (cnt_stash_used > cnt_stash_high) cnt_stash_high <= cnt_stash_used;
      if (state != S_IDLE && state != S_INIT) cnt_busy_cycles <= cnt_busy_cycles + 32'd1;

      case (state)
        // ------------------------------------------------------------ zero the memories
        S_INIT: begin
          if (init_i < 18'(NBUCK)) begin
            tab0_we <= 1'b1;
            tab0_wa <= init_i[BB_MAX-1:0];
            tab0_wd <= '0;
            tab1_we <= 1'b1;
            tab1_wa <= init_i[BB_MAX-1:0];
            tab1_wd <= '0;
          end
          if (init_i < 18'(NBOOK)) begin
            cache_we <= 1'b1;
            cache_wa <= init_i[BK_W-1:0];
            cache_wd <= '0;
          end
          if (init_i < 18'(1 << BS_W)) begin
            l1_we <= 1'b1;
            l1_wa <= init_i[BS_W-1:0];
            l1_wd <= '0;
          end
          init_i <= init_i + 18'd1;
          if (init_i == 18'((1 << 17) - 1)) state <= S_IDLE;
        end

        // ------------------------------------------------------------ accept an event
        S_IDLE: begin
          if (in_valid) begin
            e_op <= in_op;
            e_ch <= in_ch;
            e_seq <= in_seq;
            e_sec <= in_sec;
            e_id <= in_id;
            e_price <= in_price;
            e_qty <= in_qty;
            e_side <= in_side;
            e_ts <= in_ts;
            e_odd <= in_odd;
            e_b0 <= bucket(in_k, 1'b0, bbits);
            e_b1 <= bucket(in_k, 1'b1, bbits);
            mb_book <= '0;
            mb_mode <= (in_op == OP_SEQ_RESET || (in_op == OP_DR && in_aux == 32'd1) ||
                        (in_op == OP_RECOVERY && in_aux == REC_CLEAR)) ? MB_CLEAR :
                       (in_op == OP_RECOVERY && in_aux == REC_LIVE) ? MB_FORCE : MB_STALE;
            mb_quiet <= in_op == OP_RECOVERY && in_aux == REC_BEGIN;
            if (in_op == OP_RECOVERY && in_aux == REC_LIVE) quiet[in_ch] <= 1'b0;
            case (in_op)
              OP_ADD, OP_ADD_ODD, OP_MODIFY, OP_DELETE, OP_DELETE_ODD: state <= S_SEC;
              OP_SEQ_RESET, OP_GAP, OP_MALFORMED: state <= S_MB1;
              OP_DR: if (in_aux == 32'd1 || in_aux == 32'd2) state <= S_MB1;
              OP_RECOVERY: if (in_aux == REC_BEGIN || in_aux == REC_CLEAR || in_aux == REC_LIVE) state <= S_MB1;
              default: ;
            endcase
          end
        end

        // ------------------------------------------------------------ security; bucket and cache reads issued
        S_SEC: begin
          if (!sec_rd[SLOT_W] || e_sec[31:17] != 15'd0) begin
            cnt_unsubscribed <= cnt_unsubscribed + 32'd1;
            state <= S_IDLE;
          end else begin
            slot <= sec_rd[SLOT_W-1:0];
            tab <= slot_tab[sec_rd[SLOT_W-1:0]];
            state <= S_LOOK;
          end
        end

        // ------------------------------------------------------------ buckets and cache arrive; key match; price band
        S_LOOK: begin
          old_c <= cache_rd;
          cur_c <= cache_rd;
          stale_old <= stale[book];
          stale_new <= stale[book];
          bk0 <= tab0_rd;
          bk1 <= tab1_rd;
          occ0_q <= occupancy(tab0_rd);
          occ1_q <= occupancy(tab1_rd);
          hit <= m_hit;
          hit_t <= m_t;
          hit_w <= m_w;
          hit_s <= m_s;
          hit_e <= m_e;
          st_room <= st_free;
          st_free_q <= st_free_i;
          pr_ok <= b_range;
          pr_x <= e_price - band_lo[tab][b_idx];
          pr_step <= band_step[tab][b_idx];
          pr_base <= band_base[tab][b_idx];
          pr_recip <= band_recip[tab][b_idx];
          state <= S_DEC;
        end

        // ------------------------------------------------------------ decide
        S_DEC: begin
          state <= S_PUB;
          if (e_op == OP_ADD || e_op == OP_ADD_ODD) begin
            if (hit) begin
              cnt_duplicate_add <= cnt_duplicate_add + 32'd1;
              stale_new <= 1'b1;
            end else if (e_price != 32'd0 && !pr_good) begin
              cnt_bad_price <= cnt_bad_price + 32'd1;
              stale_new <= 1'b1;
            end else begin
              kx <= '{valid: 1'b1, sec: e_sec[16:0], odd: e_odd, id: e_id, slot: slot, side: e_side == 16'd1,
                      market: e_price == 32'd0, tick: e_price == 32'd0 ? '0 : pr_tick[TB-1:0], qty: e_qty,
                      gen: slot_gen[slot]};
              lv_side <= e_side == 16'd1;
              lv_tick <= pr_tick[TB-1:0];
              lv_dq_add <= {12'd0, e_qty};
              lv_dq_sub <= '0;
              lv_dc_add <= 20'd1;
              lv_dc_sub <= '0;
              lv_go <= e_price != 32'd0;
              state <= S_INS;
            end
          end else if (!hit) begin  // MODIFY / DELETE / DELETE_ODD
            cnt_unknown_order <= cnt_unknown_order + 32'd1;
            stale_new <= 1'b1;
          end else begin
            logic del;
            ent_t ne;
            logic [SI_W:0] dp;
            if (hit_e.side != (e_side == 16'd1)) cnt_side_mismatch <= cnt_side_mismatch + 32'd1;
            if (e_op == OP_MODIFY) cnt_modifies <= cnt_modifies + 32'd1;
            else cnt_deletes <= cnt_deletes + 32'd1;
            del = e_op != OP_MODIFY || e_qty == 32'd0;
            lv_side <= hit_e.side;
            lv_tick <= hit_e.tick;
            lv_dq_add <= del ? 44'd0 : {12'd0, e_qty};
            lv_dq_sub <= {12'd0, hit_e.qty};
            lv_dc_add <= '0;
            lv_dc_sub <= del ? 20'd1 : 20'd0;
            ne = hit_e;
            ne.qty = e_qty;
            ne.valid = !del;
            if (hit_t == 2'd2) begin
              st_e[hit_s] <= ne;
            end else begin
              dp = drain_pick(hit_t[0], hit_t[0] ? e_b1 : e_b0);
              if (del && dp[SI_W]) begin
                ne = st_e[dp[SI_W-1:0]];
                st_e[dp[SI_W-1:0]].valid <= 1'b0;
              end
              if (hit_t[0]) begin
                tab1_we <= 1'b1;
                tab1_wa <= e_b1;
                tab1_wd <= put_way(bk1, hit_w, ne);
              end else begin
                tab0_we <= 1'b1;
                tab0_wa <= e_b0;
                tab0_wd <= put_way(bk0, hit_w, ne);
              end
            end
            if (!hit_e.market) state <= S_LVL;
          end
        end

        // ------------------------------------------------------------ store an order
        S_INS: begin
          if (occ0_q != 3'd4 || occ1_q != 3'd4) begin
            if (occ1_q < occ0_q) begin
              tab1_we <= 1'b1;
              tab1_wa <= e_b1;
              tab1_wd <= put_way(bk1, first_free(bk1), kx);
            end else begin
              tab0_we <= 1'b1;
              tab0_wa <= e_b0;
              tab0_wd <= put_way(bk0, first_free(bk0), kx);
            end
            stored();
          end else if (st_room) begin  // cuckoo kicks, starting in table 1
            kt <= 1'b0;
            kb <= e_b0;
            kd <= bk0;
            kn <= '0;
            state <= S_KICK;
          end else begin
            cnt_table_full <= cnt_table_full + 32'd1;
            stale_new <= 1'b1;
            state <= S_PUB;
          end
        end

        S_KICK: begin  // place kx in way (kick_ctr mod 4), take the evicted entry
          if (kt) begin
            tab1_we <= 1'b1;
            tab1_wa <= kb;
            tab1_wd <= put_way(kd, kick_ctr[1:0], kx);
          end else begin
            tab0_we <= 1'b1;
            tab0_wa <= kb;
            tab0_wd <= put_way(kd, kick_ctr[1:0], kx);
          end
          kx <= way(kd, kick_ctr[1:0]);
          kt <= !kt;
          kick_ctr <= kick_ctr + 32'd1;
          cnt_kicks <= cnt_kicks + 32'd1;
          kn <= kn + 5'd1;
          state <= S_KRD;
        end

        S_KRD: begin  // the evicted entry's bucket in the other table is being read
          kb <= kx_b;
          state <= S_KCHK;
        end

        S_KCHK: begin
          kd <= kr;
          if (kr_free) begin
            if (kt) begin
              tab1_we <= 1'b1;
              tab1_wa <= kb;
              tab1_wd <= put_way(kr, first_free(kr), kx);
            end else begin
              tab0_we <= 1'b1;
              tab0_wa <= kb;
              tab0_wd <= put_way(kr, first_free(kr), kx);
            end
            stored();
          end else if (kn == 5'(MAXKICK)) begin
            st_e[st_free_q] <= kx;
            st_h1[st_free_q] <= kx_h1;
            st_h2[st_free_q] <= kx_h2;
            stored();
          end else begin
            state <= S_KICK;
          end
        end

        // ------------------------------------------------------------ level update
        S_LVL: begin  // ladder, L0, L1 reads in flight
          lv_price <= price_of(tab, lv_tick);
          state <= S_LVL2;
        end

        S_LVL2: begin
          lad_we <= 1'b1;
          lad_wa <= {lv_bs, lv_tick};
          lad_wd <= {lv_nq, lv_nc};
          l0_we <= 1'b1;
          l0_wa <= {lv_bs, lv_tick[TB-1:6]};
          l0_wd <= lv_nword;
          l1_we <= 1'b1;
          l1_wa <= lv_bs;
          l1_wd <= lv_nl1;
          l1_cur <= lv_nl1;
          lv_nq_q <= lv_nq;
          lv_nc_q <= lv_nc;
          state <= S_CACHE;
        end

        S_CACHE: begin
          if (lv_side) cur_c.ask <= ca_side;
          else cur_c.bid <= ca_side;
          if (ca_refill) begin
            rf_all <= ca_side.n == 4'd0;
            rf_start <= ca_side.n == 4'd0 ? '0 : ca_side.e[ca_last].tick;
            state <= S_RF0;
          end else begin
            state <= S_PUB;
          end
        end

        // ------------------------------------------------------------ refill: best level worse than the cache
        S_RF0: state <= S_RF1;  // L0 word of the cache's worst tick in flight

        S_RF1: begin
          if (!rf_all && rf_w0[6]) begin
            rf_tick <= {rf_start[TB-1:6], rf_w0[5:0]};
            state <= S_RF2;
          end else if (rf_l1[WI_W]) begin
            rf_word <= rf_l1[WI_W-1:0];
            state <= S_RF1B;  // that L0 word in flight
          end else begin
            state <= S_PUB;   // no deeper level
          end
        end

        S_RF1B: begin
          rf_tick <= {rf_word, rf_w1[5:0]};
          state <= S_RF2;
        end

        S_RF2: state <= S_RF3;  // ladder entry in flight

        S_RF3: begin
          if (lv_side) begin
            cur_c.ask.e[cur_c.ask.n] <= '{tick: rf_tick, price: price_of(tab, rf_tick), qty: lad_rd[63:20],
                                          cnt: lad_rd[19:0]};
            cur_c.ask.n <= cur_c.ask.n + 4'd1;
          end else begin
            cur_c.bid.e[cur_c.bid.n] <= '{tick: rf_tick, price: price_of(tab, rf_tick), qty: lad_rd[63:20],
                                          cnt: lad_rd[19:0]};
            cur_c.bid.n <= cur_c.bid.n + 4'd1;
          end
          state <= S_PUB;
        end

        // ------------------------------------------------------------ write back, publish
        S_PUB: begin
          cache_we <= 1'b1;
          cache_wa <= book;
          cache_wd <= cur_c;
          stale[book] <= stale_new;
          if ((cur_c != old_c || stale_new != stale_old) && !quiet[slot_ch[slot]]) emit(slot, e_odd, cur_c, stale_new);
          state <= S_IDLE;
        end

        // ------------------------------------------------------------ walk the books: clear or mark stale
        S_MB1: begin
          if (picked(mb_book[BK_W-1:1])) state <= S_MB2;  // cache read in flight
          else mb_next();
        end

        S_MB2: begin
          if (mb_mode == MB_FORCE) begin  // RECOVERY live: publish as is
            emit(mb_book[BK_W-1:1], mb_book[0], cache_rd, stale[mb_book]);
            mb_next();
          end else if (mb_mode == MB_CLEAR) begin
            if (!mb_book[0]) slot_gen[mb_book[BK_W-1:1]] <= slot_gen[mb_book[BK_W-1:1]] + 1'b1;
            cache_we <= 1'b1;
            cache_wa <= mb_book;
            cache_wd <= '0;
            stale[mb_book] <= 1'b0;
            l1_we <= 1'b1;
            l1_wa <= {mb_book, 1'b0};
            l1_wd <= '0;
            cnt_book_clears <= cnt_book_clears + 32'd1;
            if ((cache_rd != '0 || stale[mb_book]) && !quiet[slot_ch[mb_book[BK_W-1:1]]])
              emit(mb_book[BK_W-1:1], mb_book[0], '0, 1'b0);
            state <= S_MB3;
          end else begin
            stale[mb_book] <= 1'b1;
            if (!stale[mb_book] && !quiet[slot_ch[mb_book[BK_W-1:1]]]) emit(mb_book[BK_W-1:1], mb_book[0], cache_rd, 1'b1);
            mb_next();
          end
        end

        S_MB3: begin
          l1_we <= 1'b1;
          l1_wa <= {mb_book, 1'b1};
          l1_wd <= '0;
          mb_next();
        end

        default: state <= S_IDLE;
      endcase
    end
  end

endmodule
