/*
* Traffic Generator — one single-port issue engine.
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* Plan: docs/superpowers/plans/2026-08-12-tgen-replicated-single-port-bandwidth-plan.md
*
* ONE instance drives ONE coherent AXI-MM port. Two instances plus the AXI-domain
* controller in traffic_generator_axi.sv replace the old shared-index dual-port
* allocator, which is superseded (plan §8) — do not reintroduce a two-slot
* allocator here. Everything in this module is per-port and private: task FSM,
* address/pattern cursors, AXI ID allocator, issue/response counters, error
* capture, fence sub-state, follow-up read, latency timer and rate pacer.
*
* Two paths were deliberately built to be SHORT, because the shared allocator's
* versions of them were the design's worst setup paths at 400 MHz (-0.650 ns,
* fit of 2026-08-11: allocated -> `cfg_times - allocated` -> grant_p0 ->
* two cascaded 64-bit adds -> next_pattern):
*   1. `remaining` is a REGISTERED down-counter, so "is there work left" is the
*      OR-reduction `|remaining` instead of a 32-bit subtract and compare.
*   2. Exactly ONE 64-bit add feeds each cursor, because one port allocates at
*      most one index per cycle. There is no second grant term to cascade.
* Keep both properties if you touch the allocator.
*
* Clock domain: axi_clk (the CXL IP PLD clock) only. Every control input is a
* one-cycle pulse generated in this domain by the controller; nothing here may
* be driven directly from the CSR clock (plan §2).
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator_engine (
    input  logic        axi_clk,
    input  logic        axi_reset_n,

    // ========================================================================
    // Control from the AXI-domain global controller. cfg_in is held stable by
    // the controller; cfg_load / start / stop / clear are one-cycle pulses.
    // ========================================================================
    input  tgen_cfg_t   cfg_in,
    input  logic        cfg_load,   // latch cfg_in into this engine's config
    input  logic        start,      // IDLE -> EXEC_REQ using the latched config
    input  logic        stop,       // stop issuing new ops, then drain
    input  logic        clear,      // soft reset; preserves the ID allocator

    // ========================================================================
    // Status back to the controller
    // ========================================================================
    output logic        idle,
    output logic        done,       // terminal; holds until `clear`
    output logic        exec,       // in EXEC_REQ  (bstat residency)
    output logic        waiting,    // in WAIT_RESP (bstat residency)
    output logic        in_fence_o,
    // Combinational verdict on the LATCHED config: 1 = a START_BOTH covering
    // this port must be refused. The controller reads it before it produces a
    // start pulse, so a refused launch issues nothing. Always 0 for a
    // non-pressure config — see tgen_pressure_launch_bad().
    output logic        launch_bad,
    output tgen_port_rsp_t port_rsp,

    // ========================================================================
    // AXI Manager Interface to CXL IP (one port)
    // ========================================================================
    output logic [11:0]  axi_awid,
    output logic [63:0]  axi_awaddr,
    output logic [9:0]   axi_awlen,
    output logic [2:0]   axi_awsize,
    output logic [1:0]   axi_awburst,
    output logic [1:0]   axi_awlock,
    output logic [3:0]   axi_awcache,
    output logic [2:0]   axi_awprot,
    output logic [3:0]   axi_awqos,
    output logic [3:0]   axi_awregion,
    output logic [6:0]   axi_awuser,
    output logic [5:0]   axi_awatop,
    output logic         axi_awvalid,
    input  logic         axi_awready,

    output logic [511:0] axi_wdata,
    output logic [63:0]  axi_wstrb,
    output logic         axi_wlast,
    output logic         axi_wuser,
    output logic         axi_wvalid,
    input  logic         axi_wready,

    input  logic [11:0]  axi_bid,
    input  logic [1:0]   axi_bresp,
    input  logic [3:0]   axi_buser,
    input  logic         axi_bvalid,
    output logic         axi_bready,

    output logic [11:0]  axi_arid,
    output logic [63:0]  axi_araddr,
    output logic [9:0]   axi_arlen,
    output logic [2:0]   axi_arsize,
    output logic [1:0]   axi_arburst,
    output logic [1:0]   axi_arlock,
    output logic [3:0]   axi_arcache,
    output logic [2:0]   axi_arprot,
    output logic [3:0]   axi_arqos,
    output logic [3:0]   axi_arregion,
    output logic [5:0]   axi_aruser,
    output logic         axi_arvalid,
    input  logic         axi_arready,

    input  logic [11:0]  axi_rid,
    input  logic [511:0] axi_rdata,
    input  logic [1:0]   axi_rresp,
    input  logic         axi_rlast,
    input  logic         axi_ruser,
    input  logic         axi_rvalid,
    output logic         axi_rready,

    // ========================================================================
    // Global outstanding-window credit (device_admission ds 2026-09-08 §2).
    //
    // The engine asks for a credit when it has an offer ready, and may only
    // present VALID once it HOLDS one. That order is forced by AXI: VALID
    // cannot be withdrawn (§A3.2.1), so a shared `O < N` term on the valid
    // would make one port's acceptance retract the other port's already
    // asserted VALID. Holding a reservation makes the offer irrevocable
    // before it is visible.
    //
    // win_bypass is bit-for-bit the pre-limiter engine: with N = 0 the credit
    // is ignored entirely rather than granted a cycle later, so no existing
    // caller acquires a cycle of issue latency.
    // ========================================================================
    output logic                       win_req,
    input  logic                       win_grant,
    input  logic                       win_bypass,

    // ========================================================================
    // Unified-trace self-report (the container owns the ring and arbitrates)
    // ========================================================================
    input  logic [TGEN_TRACE_TS_W-1:0] ts_now,
    input  logic                       global_running,
    output tgen_evt_t                  trace_evt,
    output logic                       trace_push,

    // ========================================================================
    // Walker (doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §5). A second
    // source for next_addr and nothing else: lap / wrap / budget / stop /
    // refuse / DONE all stay exactly as they are.
    //   walk_bank  quasi-static from the CSR domain. Sampled on cfg_load ONLY,
    //              which is why the host contract is "write the bank, write
    //              CTRL, then CONFIG/LAUNCH" — a bank write after CONFIG
    //              affects the NEXT task, not the armed one.
    //   walk_step  one-cycle axi_clk pulse; one shadow step. Dropped when the
    //              engine is not in EXEC_REQ or the slot is empty (not queued).
    //   walk_rb    cnt / latched cfg / last consumed address / digest.
    // ========================================================================
    input  tgen_walk_bank_t walk_bank,
    input  logic            walk_step,
    output tgen_walk_rb_t   walk_rb,

    // ========================================================================
    // Partial write (ds 2026-09-10 §3.1). pw_bank is quasi-static from the CSR
    // domain and sampled on cfg_load ONLY, exactly like walk_bank — so the
    // strobe a task runs with is the one the host armed BEFORE its CONFIG.
    // pw_rb crosses back unsynchronized and is valid by protocol only while
    // the port is quiescent, exactly like walk_rb.
    // ========================================================================
    input  tgen_pw_bank_t   pw_bank,
    output tgen_pw_rb_t     pw_rb
);

    // ========================================================================
    // FSM
    // ========================================================================
    // ENG_IDLE      — no task; waits for `start`.
    // ENG_EXEC_REQ  — drive AW/W or AR until every op is issued (or `stop`).
    // ENG_WAIT_RESP — drain B/R. On a follow-up read, jump back to EXEC_REQ.
    // ENG_DONE      — terminal. Status is frozen and readable by the
    //                 controller until it pulses `clear`. Replaces the old
    //                 PUSH_RSP: the rsp FIFO now belongs to the container, so
    //                 one aggregated packet covers both engines.
    typedef enum logic [1:0] {
        ENG_IDLE,
        ENG_EXEC_REQ,
        ENG_WAIT_RESP,
        ENG_DONE
    } eng_state_t;

    eng_state_t state, state_next;

    // ---- latched config ----------------------------------------------------
    logic [63:0] cfg_address;
    logic [63:0] cfg_pattern;
    logic [63:0] cfg_pattern_delta;
    logic [31:0] cfg_times;
    logic [31:0] cfg_stride;
    logic [11:0] cfg_cache_hint;
    // The byte strobe this task drives on every non-barrier W beat. Latched,
    // not wired straight through, so a CSR write mid-task cannot change the
    // strobe under an AW that has already been accepted.
    logic [63:0] cfg_wstrb;
    // Whole mode word is latched, not the two bits the datapath uses: the
    // launch guard has to see the RETIRED bit 2 as well, and a guard that
    // silently could not observe a bit it claims to refuse would be a lie.
    logic [TGEN_MODE_WIDTH-1:0] cfg_mode;
    logic [TGEN_RATE_ACC_W-1:0] cfg_rate_inc;   // 0 = unpaced

    wire mode_serialize    = cfg_mode[TGEN_MODE_SERIALIZE_BIT];
    wire mode_fence_writes = cfg_mode[TGEN_MODE_FENCE_WR_BIT];
    wire mode_pressure     = cfg_mode[TGEN_MODE_PRESSURE_BIT];

    // ---- pressure-mode config (latched with the rest of the config) --------
    // pressure_base is deliberately NOT a separate register: it would be a
    // bit-for-bit duplicate of cfg_address (same cfg_load source, never written
    // anywhere else), i.e. 64 redundant flops feeding the same wrap mux with
    // identical timing. cfg_address IS the active-set base.
    logic        pressure_bounded;     // PRESSURE_OPS != 0 -> finite run
    logic [31:0] pressure_ops_limit;

    // ---- walker config (latched with the rest of the config, spec §5.1) ----
    // BASE/BASIS come from the quasi-static bank; CTRL comes from the command
    // packet. Both are captured on the SAME cfg_load edge, so the pair the
    // engine runs is always the pair the host armed together.
    tgen_walk_cfg_t                                wk_cfg;
    logic [63:0]                                   wk_base;
    logic [TGEN_WALK_NBASIS-1:0][TGEN_WALK_KW-1:0] wk_basis;

    // ---- execution state ---------------------------------------------------
    logic        slot_valid;
    logic [63:0] slot_addr;
    logic [63:0] slot_pattern;
    logic [11:0] slot_id;
    logic [11:0] id_ctr;          // survives `clear`, cold reset only (§2.2.2.5)
    logic [31:0] remaining;       // ops not yet handed to the slot
    logic [31:0] lap_remaining;   // pressure: active-set entries left this lap
    logic [63:0] next_addr;
    logic [63:0] next_pattern;
    logic [31:0] req_counter;
    logic [31:0] resp_counter;
    logic        is_write_task;
    logic [1:0]  error_resp;
    logic        do_followup_rd;
    logic        in_followup_read;
    logic        aw_done, w_done;
    logic        in_fence;
    logic        stopping;        // a `stop` was seen; issue no more user ops

    assign in_fence_o = in_fence;

    wire ar_hs = axi_arvalid && axi_arready;
    wire aw_hs = axi_awvalid && axi_awready;
    wire w_hs  = axi_wvalid  && axi_wready;

    // full AW+W completion for the current offering (user write or barrier)
    wire wr_cmpl = (aw_done || aw_hs) && (w_done || w_hs);

    // ------------------------------------------------------------------------
    // Walker state and datapath (spec §5.1).
    //
    // THE ONE INVARIANT: the i-th address consumed by a handshake equals
    // plat_walk_addr(BASE, K, m, i, gray). Everything below exists to make it
    // exactly true, and every RTL test comes back to it.
    //
    // The path is split at a register so neither half is long at 400 MHz:
    //   wk_cnt -> +2 -> code -> wk_code_nx        24-bit carry chain + one XOR
    //   wk_code_nx, wk_basis, wk_base -> tree     2-3 LUT levels
    // ------------------------------------------------------------------------
    logic [TGEN_WALK_CNT_W-1:0]  wk_cnt;      // index of the addr now in next_addr
    logic [TGEN_WALK_CODE_W-1:0] wk_code_nx;  // code(wk_cnt + 1), registered
    logic [TGEN_WALK_CNT_W-1:0]  wk_nhs;      // addresses consumed (== req_counter)
    logic [63:0]                 wk_last;     // last consumed address
    logic [63:0]                 wk_acc;      // rotl1-xor digest

    wire wk_en     = wk_cfg.en;
    wire wk_shadow = wk_en && (wk_cfg.run_mode != TGEN_WALK_ISSUE);
    wire wk_free   = (wk_cfg.run_mode == TGEN_WALK_SHADOW_FREE);
    // Pressure wrap, expressed on the lap counter exactly as the stride path
    // does, so "wrap" means the same thing in both address modes.
    wire wk_wrap   = mode_pressure && (lap_remaining == 32'd1);
    // Registered inputs only — no combinational term from this cycle.
    wire [63:0] wk_addr_nx = tgen_walk_tree(wk_base, wk_basis, wk_cfg.m,
                                            wk_code_nx);

    // issue / response completion of a USER op (the fence barrier is excluded
    // from both counters, so its AW/B never advance the task).
    //
    // In a SHADOW run no AXI leaves the engine, so a step IS the handshake and
    // acknowledges itself: req_counter == resp_counter at all times, WAIT_RESP
    // falls straight through, and the whole DONE / cycles / bstat / rsp path
    // runs unchanged. That is the point of doing it here rather than adding a
    // second completion path.
    // The EXEC_REQ term is load-bearing, and it is what "a STEP that arrives
    // while the engine is not issuing is DROPPED, not queued" means. Without
    // it, a graceful stop that parks an address in the slot would let one more
    // shadow step fire in WAIT_RESP and pull an address into the digest that
    // an ISSUE run would never have put on the wire.
    wire hs_axi  = is_write_task ? (!in_fence && slot_valid && wr_cmpl) : ar_hs;
    wire hs      = wk_shadow ? ((state == ENG_EXEC_REQ) && slot_valid &&
                                (wk_free || walk_step))
                             : hs_axi;
    wire resp_hs = wk_shadow ? hs
                 : is_write_task ? (axi_bvalid && axi_bready && !in_fence)
                                 : (axi_rvalid && axi_rready && axi_rlast);

    // serialize gate. Fence implies write-serialization: there is no meaningful
    // way to overlap user writes when each is followed by its own barrier.
    // Reads ignore fence (this IP has no read-barrier op).
    wire serial_now     = mode_serialize || (mode_fence_writes && is_write_task);
    wire no_outstanding = (req_counter == resp_counter);
    wire serial_ok      = !serial_now || no_outstanding;


    // ------------------------------------------------------------------------
    // Issue-rate pacer (TGEN_RATE, fpga_spec §4.10) — a token bucket on the
    // ISSUE side, one per engine. This engine drives one port, so its ceiling
    // is one token per cycle = 400 Mops/s at the 400 MHz PLD clock; the host
    // reaches an aggregate 0-800 Mops/s by splitting a total across the two
    // engines (plan §1), NOT by programming a shared bucket.
    //
    // The token is PRE-CHARGED into `pace_armed` rather than deducted at the
    // handshake, which is what makes the gate AXI-legal: once armed, the port
    // stays armed until its own op handshakes, so a valid raised under pacing
    // is never retracted. For a write, "its own op handshakes" is the full
    // AW+W pair (hs), so a half-done write holds its token across the stall.
    //
    // SPEND, then add, then clamp — in that order, and the bucket is TWO tokens
    // deep. Clamping the sum before subtracting discards supply the port had
    // already earned and the achieved rate lands below the programmed cap
    // (measured on the shared-bucket version: a 1.5-token cap delivered 1.0).
    // Depth: the port spends at most 1 token/cycle, so the residue is < 1
    // token and the next increment is <= 1 token; 2 is exactly enough.
    //
    // The barrier op injected by fence_writes is NOT paced: it is not a user
    // op, and the token held at that moment belongs to the parked user write.
    //
    // Pacing withholds `valid`; it does not stall against `ready`. BSTAT
    // ar_stall/aw_stall stays a pure fabric-backpressure signal under a cap.
    // ------------------------------------------------------------------------
    logic [TGEN_RATE_ACC_W-1:0] pace_acc;
    logic                       pace_armed;

    wire pace_off  = (cfg_rate_inc == '0);
    wire pace_want = (state == ENG_EXEC_REQ) && (!pace_armed || hs);
    wire pace_have = (pace_acc >= TGEN_RATE_TOKEN);
    wire pace_charge = !pace_off && pace_want && pace_have;
    wire pace_ok     = pace_off || pace_armed;

    wire [TGEN_RATE_SUM_W-1:0] pace_acc_raw =
        TGEN_RATE_SUM_W'(pace_acc)
      - (pace_charge ? TGEN_RATE_SUM_W'(TGEN_RATE_TOKEN) : '0)
      + TGEN_RATE_SUM_W'(cfg_rate_inc);
    wire [TGEN_RATE_ACC_W-1:0] pace_acc_next =
        (pace_acc_raw > TGEN_RATE_SUM_W'(TGEN_RATE_CAP))
            ? TGEN_RATE_CAP : pace_acc_raw[TGEN_RATE_ACC_W-1:0];

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            pace_acc   <= TGEN_RATE_CAP;
            pace_armed <= 1'b0;
        end else if (start || clear) begin
            // Prime the bucket full on every launch so a task's opening ops are
            // not charged for the idle time before it. The cap governs the
            // steady state; the +2 burst is the documented bound.
            pace_acc   <= TGEN_RATE_CAP;
            pace_armed <= 1'b0;
        end else begin
            pace_acc   <= pace_acc_next;
            pace_armed <= (pace_armed && !hs) || pace_charge;
        end
    end

    // ------------------------------------------------------------------------
    // Global outstanding-window credit (device_admission ds 2026-09-08 §2).
    //
    // `win_held` IS the reservation: the limiter grants it, the address
    // handshake that consumes the offer clears it, so exactly one AXI request
    // rides on one credit. Holding it before VALID goes up is what keeps the
    // gate AXI-legal -- a shared `O < N` term on the valid would let the other
    // port's acceptance retract this port's already-asserted VALID (§A3.2.1).
    //
    // The request is raised only when the engine would otherwise be ready to
    // present. Asking while the pacer or the serialize gate is shut would hold
    // a credit for a request that is not coming, and at N = 1 that is the
    // difference between a working window and a deadlock.
    //
    // No combinational loop: win_grant feeds a flop, and issue_ok reads the
    // flop, never the grant.
    // ------------------------------------------------------------------------
    logic win_held;
    wire  offer_ready = (state == ENG_EXEC_REQ) && slot_valid && !wk_shadow &&
                        serial_ok && pace_ok && !in_fence;
    assign win_req    = offer_ready && !win_held && !win_bypass;

    // A WRITE IN PROGRESS KEEPS ITS GATE OPEN, and this is not an optimisation
    // -- without it a write DEADLOCKS. The credit is consumed at the ADDRESS
    // handshake, which is where the limiter turns a reservation into an
    // outstanding request. But an AXI write is two handshakes: if AW goes
    // first, `win_held` clears on that cycle, and the same `issue_ok` term
    // that gates AWVALID also gates WVALID -- so W would drop and the write
    // would never finish, holding one outstanding slot for ever. The ds says
    // it directly (section 2.3): the grant protects the whole write offer, and
    // after AW is accepted a write-in-progress state carries the remaining
    // channel.
    //
    // `aw_done ^ w_done` is exactly "one channel of this write has handshaken
    // and the other has not", so it covers AW-first and W-first alike and
    // clears itself when the pair completes.
    wire  win_wip     = is_write_task && (aw_done ^ w_done);
    wire  win_ok      = win_bypass || win_held || win_wip;
    wire  issue_ok    = serial_ok && win_ok;
    // The consuming handshake. A write's credit is released to `outstanding`
    // on AW, not on W: the limiter counts AW -> B, and the engine's own
    // req_counter (AW *and* W) is a different quantity that must not be reused
    // here.
    wire  win_addr_fire = is_write_task ? (axi_awvalid && axi_awready)
                                        : (axi_arvalid && axi_arready);

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n)                 win_held <= 1'b0;
        else if (clear || start)          win_held <= 1'b0;
        else if (win_grant)               win_held <= 1'b1;
        else if (win_addr_fire)           win_held <= 1'b0;
    end

    // ------------------------------------------------------------------------
    // Allocator — ONE slot. `remaining` is registered and only ever decrements,
    // so the "work left" test is an OR-reduction, not a subtract. See the
    // timing note in the file header.
    //
    // MANUAL pressure (MODE[3] with PRESSURE_OPS == 0) has no op budget at all:
    // `remaining` is parked at 0, never decremented, and `has_work` is forced
    // true, so the engine issues until it is stopped. That keeps `grant` on
    // exactly the same registered-boolean + OR-reduction path it had before —
    // pressure adds one more registered term to an AND, not a comparator.
    // ------------------------------------------------------------------------
    wire pressure_manual = mode_pressure && !pressure_bounded;
    wire has_work = pressure_manual || (|remaining);
    wire grant    = (state == ENG_EXEC_REQ) && !in_fence && !stopping &&
                    (!slot_valid || hs) && has_work;

    // Every requested user op has been HANDED OUT and handshaken. Replaces the
    // old `req_counter >= cfg_times` test, which cannot express "no budget":
    //   normal / finite pressure — true when the budget is spent and the slot
    //     has drained. Identical to the old test cycle-for-cycle, because
    //     `remaining` and `req_counter` are the two halves of the same count.
    //   manual pressure — never true. The only exits are stop and error.
    wire issue_complete = mode_pressure
                        ? (pressure_bounded && !has_work && !slot_valid)
                        : (!has_work && !slot_valid);

    // The guard is a function of the LATCHED config, so it is valid from the
    // cfg_load edge onward — which is what lets the controller check a
    // START_BOTH against configs armed by earlier CONFIG_P* commands.
    assign launch_bad = tgen_pressure_launch_bad(cfg_mode, cfg_cache_hint,
                                                 cfg_times, cfg_stride,
                                                 global_running)
                     || tgen_walk_launch_bad_s(wk_cfg, cfg_cache_hint, cfg_mode,
                                               pressure_ops_limit)
                     || tgen_pw_launch_bad(cfg_cache_hint, cfg_wstrb);

    // ---- error detection (this port only) ----------------------------------
    wire live_err = (axi_bvalid && axi_bresp != 2'b00) ||
                    (axi_rvalid && axi_rresp != 2'b00);
    wire [1:0] eff_error_resp =
        (axi_bvalid && axi_bresp != 2'b00) ? axi_bresp :
        (axi_rvalid && axi_rresp != 2'b00) ? axi_rresp :
                                             error_resp;

    assign idle    = (state == ENG_IDLE);
    assign done    = (state == ENG_DONE);
    assign exec    = (state == ENG_EXEC_REQ);
    assign waiting = (state == ENG_WAIT_RESP);

    // ========================================================================
    // FSM next-state
    // ========================================================================
    always_comb begin
        state_next = state;
        unique case (state)
            ENG_IDLE: begin
                if (start) state_next = ENG_EXEC_REQ;
            end
            ENG_EXEC_REQ: begin
                // WAIT_RESP then drains on req_counter, not cfg_times: after a
                // graceful stop fewer ops were issued than the task asked for,
                // and it must wait for exactly what went out.
                if (live_err)                                state_next = ENG_DONE;
                else if (!in_fence && (stopping || stop))    state_next = ENG_WAIT_RESP;
                else if (!in_fence && issue_complete)        state_next = ENG_WAIT_RESP;
            end
            ENG_WAIT_RESP: begin
                if (live_err) state_next = ENG_DONE;
                else if (resp_counter >= req_counter)
                    state_next = (do_followup_rd && !stopping && !stop)
                               ? ENG_EXEC_REQ : ENG_DONE;
            end
            ENG_DONE: begin
                if (clear) state_next = ENG_IDLE;
            end
            default: state_next = ENG_IDLE;
        endcase
    end

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n)   state <= ENG_IDLE;
        else if (clear)     state <= ENG_IDLE;
        else                state <= state_next;
    end

    // ========================================================================
    // Config latch. Held separate from `start` so the controller can arm both
    // engines' configs over several CSR writes and still start them on ONE
    // axi_clk edge (plan §2).
    // ========================================================================
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            cfg_address        <= '0;
            cfg_pattern        <= '0;
            cfg_pattern_delta  <= '0;
            cfg_times          <= 32'd1;
            cfg_stride         <= 32'd64;
            cfg_cache_hint     <= 12'h0;
            // Reset is FULL LINE. Together with the host mapping its own 0 to
            // all-ones, that makes a zero-initialised config bit-for-bit the
            // pre-partial-write engine.
            cfg_wstrb          <= TGEN_WSTRB_FULL;
            cfg_mode           <= '0;
            pressure_bounded   <= 1'b0;
            pressure_ops_limit <= '0;
            cfg_rate_inc       <= '0;
            wk_cfg             <= '0;
            wk_base            <= '0;
            wk_basis           <= '0;
        end else if (cfg_load) begin
            cfg_address        <= cfg_in.address;
            cfg_pattern        <= cfg_in.pattern;
            cfg_pattern_delta  <= cfg_in.pattern_delta;
            cfg_times          <= cfg_in.times;
            cfg_stride         <= cfg_in.stride;
            cfg_cache_hint     <= cfg_in.cache_hint;
            // Off the quasi-static bank on the SAME edge as walk BASE/BASIS:
            // 64 bits do not fit in the 384-bit command FIFO next to a 348-bit
            // packet, so the strobe cannot ride the packet the way MODE does.
            cfg_wstrb          <= pw_bank.wstrb;
            cfg_mode           <= cfg_in.mode;
            // Derived here, not at `start`: at start time cfg_in is the
            // START_BOTH packet's payload, not this port's config. Everything
            // the start path needs must already be latched, which is why the
            // existing start branch below reads cfg_* and never cfg_in.
            pressure_bounded   <= (cfg_in.pressure_ops != 32'd0);
            pressure_ops_limit <= cfg_in.pressure_ops;
            // Saturate rather than truncate: a host asking for more than one
            // token per cycle means "do not pace this port", and truncating the
            // top bits would silently wrap that into a tiny cap.
            cfg_rate_inc       <= (cfg_in.rate_inc > 32'(TGEN_RATE_INC_MAX))
                                  ? TGEN_RATE_INC_MAX
                                  : cfg_in.rate_inc[TGEN_RATE_ACC_W-1:0];
            // CTRL off the command packet, BASE/BASIS off the quasi-static
            // bank, on the same edge. Sampling the bank ONLY here is what makes
            // the CDC argument hold: the bank has been stable since before this
            // command was pushed through the FIFO.
            wk_cfg             <= cfg_in.walk;
            wk_base            <= walk_bank.base;
            wk_basis           <= walk_bank.basis;
        end
    end

    // ========================================================================
    // Execution bookkeeping
    // ========================================================================
    // id_ctr is NOT cleared by `clear`: CXL IP §2.2.2.5 requires unique IDs
    // across outstanding requests, so if a previous task left an AW in flight,
    // restarting at id=0 would alias it and the IP would refuse the handshake.
    // Only cold reset clears the allocator.
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            req_counter <= '0; resp_counter <= '0; remaining <= '0;
            lap_remaining <= '0;
            next_addr <= '0;   next_pattern <= '0;
            id_ctr <= 12'h0;
            slot_valid <= 1'b0; slot_addr <= '0; slot_pattern <= '0;
            slot_id <= 12'h0;
            is_write_task <= 1'b0; error_resp <= 2'b00;
            do_followup_rd <= 1'b0; in_followup_read <= 1'b0;
            aw_done <= 1'b0; w_done <= 1'b0;
            in_fence <= 1'b0; stopping <= 1'b0;
            wk_cnt <= '0; wk_code_nx <= '0;
            wk_nhs <= '0; wk_last <= '0; wk_acc <= '0;
        end else if (clear) begin
            // lap_remaining is task-local (a cursor), so it clears here with
            // the counters. The pressure CONFIG — mode, bounded, limit — is
            // config-local and survives, exactly like cfg_times/cfg_stride:
            // a soft reset preserves the config registers.
            req_counter <= '0; resp_counter <= '0; remaining <= '0;
            lap_remaining <= '0;
            next_addr <= '0;   next_pattern <= '0;
            slot_valid <= 1'b0;
            is_write_task <= 1'b0; error_resp <= 2'b00;
            do_followup_rd <= 1'b0; in_followup_read <= 1'b0;
            aw_done <= 1'b0; w_done <= 1'b0;
            in_fence <= 1'b0; stopping <= 1'b0;
            // The walker CURSOR is task-local, like lap_remaining, and clears
            // here. The READBACK (wk_nhs / wk_last / wk_acc) deliberately does
            // NOT — same reasoning as id_ctr above, different mechanism: the
            // controller pulses `clear` on the very cycle it pushes the
            // response, so a readback cleared here would be zero by the time
            // the host's MMIO read arrives and TGEN_WALK_ACC could never be
            // compared against the golden model at all. Spec §4.2 says `start`
            // clears the digest, and `start` is the only thing that does.
            // The walker CONFIG (wk_cfg/base/basis) is config-local and
            // survives a soft reset, exactly like cfg_times/cfg_stride.
            wk_cnt <= '0; wk_code_nx <= '0;
        end else if (start) begin
            req_counter <= '0; resp_counter <= '0;
            // Pressure re-reads an active set of cfg_times lines, so cfg_times
            // sizes the LAP and the op budget comes from PRESSURE_OPS instead
            // (0 = manual, no budget, `remaining` unused and left at 0).
            remaining <= mode_pressure
                       ? (pressure_bounded ? pressure_ops_limit : 32'd0)
                       : cfg_times;
            lap_remaining <= cfg_times;
            // The walker's a0 replaces the stride base. cfg_address is still
            // written by the host to the same value (it is what
            // TGEN_DBG_CURR_ADDR and the trace readers show), but the RTL uses
            // wk_base so the two can never disagree about which one ran.
            next_addr <= wk_cfg.en ? wk_base : cfg_address;
            next_pattern <= cfg_pattern;
            // addr(0) is BASE for both orders (code(0) == 0), and code(1) == 1
            // for both orders too, so this priming is order-independent.
            wk_cnt     <= '0;
            wk_code_nx <= TGEN_WALK_CODE_W'(1);
            wk_nhs     <= '0; wk_last <= '0; wk_acc <= '0;
            slot_valid <= 1'b0;
            is_write_task <= cfg_cache_hint[4];
            error_resp <= 2'b00;
            // Follow-up read: only honored on a write task with times == 1.
            do_followup_rd <= cfg_cache_hint[5] & cfg_cache_hint[4] &
                              (cfg_times == 32'd1);
            in_followup_read <= 1'b0;
            aw_done <= 1'b0; w_done <= 1'b0;
            in_fence <= 1'b0; stopping <= 1'b0;
        end else begin
            // A stop latches; it must survive the EXEC_REQ -> WAIT_RESP edge so
            // a follow-up read is not re-entered after the drain.
            if (stop && (state == ENG_EXEC_REQ || state == ENG_WAIT_RESP))
                stopping <= 1'b1;

            // Issue / completion counters. Gated to EXEC/WAIT: after an error
            // exit, late responses still arrive (rready/bready are tied 1) and
            // must not move the forensic counters.
            if (state == ENG_EXEC_REQ || state == ENG_WAIT_RESP) begin
                req_counter  <= req_counter  + {31'h0, hs};
                resp_counter <= resp_counter + {31'h0, resp_hs};

                // Walker digest and readback ride the SAME edge as
                // req_counter, on the CONSUMPTION handshake and never on
                // grant. A graceful stop can leave a granted-but-unissued
                // address in the slot; it never goes out, so it must not enter
                // the digest either. That is what makes all three of
                //   walk_rb.cnt     == req_counter
                //   walk_rb.acc     == plat_walk_acc(req_counter)
                //   walk_rb.addr_rb == plat_walk_addr(req_counter - 1)
                // exactly true, with no "modulo an in-flight op" caveat.
                if (hs) begin
                    wk_acc  <= {wk_acc[62:0], wk_acc[63]} ^ slot_addr;
                    wk_last <= slot_addr;
                    wk_nhs  <= wk_nhs + 1'b1;
                end
            end

            case (state)
                ENG_EXEC_REQ: begin
                    if (in_fence) begin
                        // The barrier borrows the sticky AW/W flags; the user
                        // write parked in the slot has issued nothing yet
                        // (fence implies serialization), so the flags are its
                        // to reuse once the barrier's B clears them.
                        if (aw_hs) aw_done <= 1'b1;
                        if (w_hs)  w_done  <= 1'b1;
                        if (wr_cmpl) id_ctr <= id_ctr + 12'd1;
                        if (axi_bvalid && axi_bready) begin
                            in_fence <= 1'b0;
                            aw_done  <= 1'b0;
                            w_done   <= 1'b0;
                        end
                        if (axi_bvalid && axi_bresp != 2'b00)
                            error_resp <= axi_bresp;
                    end else begin
                        // ---- allocator refill (one index, one 64-bit add) ---
                        // Still exactly ONE 64-bit add on the address path in
                        // every mode. The wrap is a 2:1 mux BESIDE that add
                        // (cfg_address vs next_addr+stride), selected by a
                        // compare on the lap counter — not a second cascaded
                        // add, and not a subtract from cfg_times.
                        if (grant) begin
                            slot_addr    <= next_addr;
                            slot_pattern <= next_pattern;
                            slot_id      <= id_ctr;
                            id_ctr       <= id_ctr + 12'd1;

                            // Manual pressure has no budget to spend.
                            if (!pressure_manual)
                                remaining <= remaining - 32'd1;

                            // The lap counter is hoisted out of the address
                            // mux because it means the same thing whichever
                            // source produced the address. lap_remaining == 0
                            // is unreachable on a valid pressure launch:
                            // TIMES == 0 is refused before start, and the
                            // counter reloads at 1.
                            if (mode_pressure)
                                lap_remaining <= (lap_remaining == 32'd1)
                                               ? cfg_times
                                               : lap_remaining - 32'd1;

                            // ---- address source: walker | stride ------------
                            // The !wk_en arms below are BIT-EXACT the code they
                            // replaced; the S/P/R/B/W families are the proof.
                            if (wk_en) begin
                                // next_addr becomes addr(wk_cnt + 1). One
                                // constant AND-XOR tree, no adder, no carry.
                                next_addr  <= wk_wrap ? wk_base : wk_addr_nx;
                                wk_cnt     <= wk_wrap ? '0 : wk_cnt + 1'b1;
                                wk_code_nx <= wk_wrap
                                            ? TGEN_WALK_CODE_W'(1)
                                            : tgen_walk_code(
                                                  wk_cnt + TGEN_WALK_CNT_W'(2),
                                                  wk_cfg.gray);
                                if (!mode_pressure)
                                    next_pattern <= next_pattern + cfg_pattern_delta;
                            end else if (mode_pressure) begin
                                next_addr <= (lap_remaining == 32'd1)
                                           ? cfg_address
                                           : next_addr + {32'h0, cfg_stride};
                                // pattern is not advanced: pressure is
                                // read-only, so there is no write data to vary
                                // and this drops a 64-bit add from the path.
                            end else begin
                                next_addr    <= next_addr + {32'h0, cfg_stride};
                                next_pattern <= next_pattern + cfg_pattern_delta;
                            end
                        end
                        slot_valid <= grant ? 1'b1 : (hs ? 1'b0 : slot_valid);

                        // sticky AW/W halves: clear on completion/refill, else
                        // latch whichever half handshook
                        if (grant || hs) begin
                            aw_done <= 1'b0; w_done <= 1'b0;
                        end else if (is_write_task) begin
                            if (aw_hs) aw_done <= 1'b1;
                            if (w_hs)  w_done  <= 1'b1;
                        end

                        // Inject a barrier between consecutive user writes when
                        // fence_writes is set. Skipped after the LAST write (no
                        // follow-on op to fence) and during the follow-up read
                        // phase (a read has no barrier op).
                        if (is_write_task && axi_bvalid && axi_bready &&
                            mode_fence_writes &&
                            ((resp_counter + 1) < cfg_times) &&
                            !in_followup_read && !stopping) begin
                            in_fence <= 1'b1;
                            aw_done  <= 1'b0;
                            w_done   <= 1'b0;
                        end

                        if (axi_bvalid && axi_bresp != 2'b00)      error_resp <= axi_bresp;
                        else if (axi_rvalid && axi_rresp != 2'b00) error_resp <= axi_rresp;
                    end
                end

                ENG_WAIT_RESP: begin
                    if (axi_bvalid && axi_bresp != 2'b00)      error_resp <= axi_bresp;
                    else if (axi_rvalid && axi_rresp != 2'b00) error_resp <= axi_rresp;

                    // follow-up read hand-off
                    if (resp_counter >= req_counter && do_followup_rd &&
                        !stopping && !stop) begin
                        req_counter <= '0; resp_counter <= '0;
                        remaining   <= 32'd1;
                        next_addr   <= cfg_address;
                        is_write_task <= 1'b0;
                        do_followup_rd <= 1'b0;
                        in_followup_read <= 1'b1;
                        slot_valid <= 1'b0;
                        aw_done <= 1'b0; w_done <= 1'b0;
                    end
                end

                default: ;
            endcase
        end
    end

    // ========================================================================
    // Latency timer — cycles in EXEC_REQ + WAIT_RESP (follow-up read included).
    // Saturates at 0xFFFF_FFFF with cycles_ovfl.
    // ========================================================================
    logic [31:0] task_cycle_counter;
    logic [31:0] last_task_cycles;
    logic        cycles_ovfl;

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            task_cycle_counter <= '0;
            last_task_cycles   <= '0;
            cycles_ovfl        <= 1'b0;
        end else if (clear) begin
            task_cycle_counter <= '0;
            last_task_cycles   <= '0;
            cycles_ovfl        <= 1'b0;
        end else begin
            if (start) begin
                task_cycle_counter <= '0;
                cycles_ovfl        <= 1'b0;
            end else if (state == ENG_EXEC_REQ || state == ENG_WAIT_RESP) begin
                if (task_cycle_counter != 32'hFFFF_FFFF)
                    task_cycle_counter <= task_cycle_counter + 32'd1;
                else
                    cycles_ovfl <= 1'b1;
            end

            if ((state == ENG_EXEC_REQ || state == ENG_WAIT_RESP) &&
                state_next == ENG_DONE)
                last_task_cycles <= task_cycle_counter;
        end
    end

    // ========================================================================
    // Final status, frozen on the edge into ENG_DONE.
    // ========================================================================
    logic [2:0] final_status;
    logic [2:0] task_state_snapshot;

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            final_status        <= TASK_INVALID;
            task_state_snapshot <= TASK_IDLE;
        end else if (clear) begin
            final_status        <= TASK_INVALID;
            task_state_snapshot <= TASK_IDLE;
        end else if ((state == ENG_EXEC_REQ || state == ENG_WAIT_RESP) &&
                     state_next == ENG_DONE) begin
            // Test eff_error_resp itself, NOT a hand-rolled copy of its terms:
            // error_resp is latched by NBA on the very edge the FSM exits, so a
            // test that listed only the live b/rresp terms would report SUCCESS
            // on a real error. That drifted once on the port-0 path of the old
            // shared engine (regression: tgen_axi_tb D8/D9, now P-scenarios).
            if (eff_error_resp != 2'b00) begin
                final_status        <= {eff_error_resp, 1'b1};
                task_state_snapshot <= TASK_ERROR;
            end else if (stopping || stop) begin
                final_status        <= TASK_STOPPED;
                task_state_snapshot <= TASK_DONE;
            end else begin
                final_status        <= TASK_SUCCESS;
                task_state_snapshot <= TASK_DONE;
            end
        end
    end

    always_comb begin
        port_rsp               = '0;
        port_rsp.status        = final_status;
        port_rsp.task_state    = task_state_snapshot;
        port_rsp.error_resp    = error_resp;
        port_rsp.is_write_task = is_write_task;
        port_rsp.cycles_ovfl   = cycles_ovfl;
        port_rsp.cycles        = last_task_cycles;
        port_rsp.req_counter   = req_counter;
        port_rsp.resp_counter  = resp_counter;
        port_rsp.current_id    = id_ctr;
        port_rsp.current_addr  = next_addr;
    end

    // ========================================================================
    // Walker readback (quasi-static to the CSR domain; valid when the port is
    // quiescent, per spec §4.3 rule 4). cnt is the HANDSHAKE count, so a host
    // polling it after a STEP write sees exactly the number of addresses the
    // engine has consumed.
    //
    // cnt / acc / addr_rb count EVERY consumed address, walker or stride —
    // they are the record of the last task, not of "walker activity", and
    // `cfg.en` is what says which kind of task it was. Gating them on wk_en
    // would buy nothing (a non-walker `start` already zeroes all three) and
    // would cost the free cross-check that cnt == req_counter in every mode.
    // ========================================================================
    always_comb begin
        walk_rb         = '0;
        walk_rb.cnt     = wk_nhs;
        walk_rb.cfg     = wk_cfg;
        walk_rb.addr_rb = wk_last;
        walk_rb.acc     = wk_acc;
    end

    // ========================================================================
    // Partial-write witness (ds §5.1).
    //
    // The existing TGEN trace records hint / PA / issue / done and NOT the
    // strobe, so without this the only evidence that a partial write went out
    // would be the CSR the host itself wrote. These two registers watch the W
    // HANDSHAKE instead:
    //   witness  the strobe on the last non-barrier W beat. Says what the wire
    //            carried, not what the host asked for.
    //   pbeats   how many non-barrier W beats carried a strobe that was NOT
    //            all-ones. A bandwidth cell differences it and can then say
    //            EVERY beat was partial, rather than only the last one.
    // Both are free-running and survive `clear`: a task boundary is not a
    // meaningful epoch for them, and the host differences pbeats around the
    // window it cares about. 48 bits is ~8 days at one beat per 400 MHz cycle.
    // ========================================================================
    logic [63:0]                 pw_witness;
    logic [TGEN_PW_PBEATS_W-1:0] pw_pbeats;
    wire user_w_hs = w_hs && !in_fence;

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            pw_witness <= '0;
            pw_pbeats  <= '0;
        end else if (user_w_hs) begin
            pw_witness <= axi_wstrb;
            if (axi_wstrb != TGEN_WSTRB_FULL) pw_pbeats <= pw_pbeats + 1'b1;
        end
    end

    always_comb begin
        pw_rb         = '0;
        pw_rb.witness = pw_witness;
        pw_rb.pbeats  = pw_pbeats;
    end

    // ========================================================================
    // AXI Manager outputs
    // ========================================================================
    assign axi_awid     = in_fence ? id_ctr : slot_id;
    assign axi_awaddr   = in_fence ? next_addr : slot_addr;
    assign axi_awlen    = 10'd0;
    assign axi_awsize   = 3'b110;
    assign axi_awburst  = 2'b00;
    assign axi_awlock   = 2'b00;
    assign axi_awcache  = 4'b0000;
    assign axi_awprot   = 3'b000;
    assign axi_awqos    = 4'b0000;
    assign axi_awregion = 4'b0000;

    // a{w,r}user layout (IP user guide §2.2.2.7, Tables 6 & 9):
    //   [3:0] = cache hint / extended op
    //   [4]   = D2HReq control: 0 = host bias, 1 = bypass the host (device bias)
    //   [5]   = Target HDM (0 = host-attached, 1 = device HDM)
    // Without target_hdm set, the IP treats any HDM-range PA as a host-memory
    // request and the DCOH MSHR wedges — see doc/hdm_wedge_issue.md.
    //
    // [4] used to be tied to 0. It is now driven from TGEN_CACHE_HINT[7] so
    // software can run device-bias HDM traffic. There is NO RTL proof that the
    // PA is inside HDM when bit 7 is set — that gate, and the mandatory
    // tgen_ext_flush_dev() after every device-bias cell, belong to the host.
    // The one bit-7 rule the RTL does enforce is that pressure mode refuses it.
    wire target_hdm = cfg_cache_hint[6];
    wire d2h_bypass = cfg_cache_hint[7];
    // While in_fence the AW carries the barrier hint instead of the user hint;
    // target_hdm is mirrored for safety even though the barrier is
    // address-agnostic (the IP keys HDM-vs-host on awuser[5]).
    wire [3:0] eff_aw_hint = in_fence ? TGEN_HINT_EXT_BARRIER
                                      : cfg_cache_hint[3:0];
    wire drive_write = is_write_task || in_fence;

    // 7 bits exactly: {pad, target_hdm, D2HReq, hint[3:0]}. The historical form
    // wrote a 2-bit pad, i.e. an 8-bit value into a 7-bit port; the truncated
    // MSB was a constant 0 so the wire value never differed, but it produced a
    // standing WIDTHTRUNC that masked real ones.
    // The injected barrier mirrors d2h_bypass for the same reason it mirrors
    // target_hdm: the barrier is address-agnostic, but the IP keys its
    // interpretation off these sideband bits, so it must not straddle biases.
    assign axi_awuser   = (state == ENG_EXEC_REQ && drive_write) ?
                          {1'b0, target_hdm, d2h_bypass, eff_aw_hint} : 7'b0;
    assign axi_awatop   = 6'b0;
    // !wk_shadow on all three valids is the ONLY thing that keeps a shadow run
    // off the wire. It is a term on the valid, not a state, so nothing else in
    // the FSM has to know that shadow mode exists.
    assign axi_awvalid  = !wk_shadow &&
                          (state == ENG_EXEC_REQ) && drive_write && !aw_done &&
                          (in_fence || (slot_valid && issue_ok && pace_ok));

    assign axi_wdata  = {8{slot_pattern}};
    // THE BARRIER STAYS FULL-LINE. in_fence drives an extended op (awuser
    // 4'b0011), not a data write; masking its strobe would change what the IP
    // is being asked to do, and the barrier is the one write in this engine
    // whose bytes nobody reads back. Everything else carries the task's mask,
    // which for every caller that never touched TGEN_PW_WSTRB is all-ones.
    assign axi_wstrb  = in_fence ? TGEN_WSTRB_FULL : cfg_wstrb;
    assign axi_wlast  = 1'b1;
    assign axi_wuser  = 1'b0;
    assign axi_wvalid = !wk_shadow &&
                        (state == ENG_EXEC_REQ) && drive_write && !w_done &&
                        (in_fence || (slot_valid && issue_ok && pace_ok));

    assign axi_bready = 1'b1;

    assign axi_arid     = slot_id;
    assign axi_araddr   = slot_addr;
    assign axi_arlen    = 10'd0;
    assign axi_arsize   = 3'b110;
    assign axi_arburst  = 2'b00;
    assign axi_arlock   = 2'b00;
    assign axi_arcache  = 4'b0000;
    assign axi_arprot   = 3'b000;
    assign axi_arqos    = 4'b0000;
    assign axi_arregion = 4'b0000;
    // aruser is 6 b: {target_hdm, D2HReq, hint[3:0]}. The follow-up read
    // inherits target_hdm and d2h_bypass — it reads the same PA.
    assign axi_aruser   = {target_hdm, d2h_bypass,
                           in_followup_read ? cfg_cache_hint[11:8]
                                            : cfg_cache_hint[3:0]};
    assign axi_arvalid  = !wk_shadow &&
                          (state == ENG_EXEC_REQ) && !is_write_task &&
                          slot_valid && issue_ok && pace_ok;

    assign axi_rready = 1'b1;

    // ========================================================================
    // Unified-trace self-report. Two beats per user op:
    //   ISSUE    on AR-accept (read) / AW-accept (write, non-fence)
    //   COMPLETE on R-last (read) / B (write); op_id from the response id so the
    //            host can match it to the issue.
    // Barrier ops are excluded to keep the per-op view clean. The container
    // arbitrates between the two engines and enforces the one-beat-per-cycle
    // ring rule.
    // ========================================================================
    wire tgen_ar_issue = (state == ENG_EXEC_REQ) && !is_write_task && ar_hs;
    wire tgen_aw_issue = (state == ENG_EXEC_REQ) && is_write_task && !in_fence &&
                         aw_hs;
    wire tgen_r_done   = axi_rvalid && axi_rready && axi_rlast;
    wire tgen_b_done   = axi_bvalid && axi_bready && !in_fence;

    always_comb begin
        trace_push           = 1'b0;
        trace_evt            = '0;
        trace_evt.timestamp  = ts_now;
        trace_evt.cache_hint = cfg_cache_hint[3:0];
        trace_evt.target_hdm = target_hdm;
        // The bit actually driven onto a{r,w}user[4], not a constant. This is
        // the only way software can confirm a device-bias run took effect.
        trace_evt.d2h_bypass = d2h_bypass;
        trace_evt.op_id      = slot_id;
        trace_evt.addr       = slot_addr[51:6];      // DONE: best-effort (R/B carry no addr)
        if (global_running) begin
            if (tgen_ar_issue) begin
                trace_push      = 1'b1;
                trace_evt.kind  = TGEN_EV_ISSUE; trace_evt.dir = 1'b0;
            end else if (tgen_aw_issue) begin
                trace_push      = 1'b1;
                trace_evt.kind  = TGEN_EV_ISSUE; trace_evt.dir = 1'b1;
            end else if (tgen_r_done) begin
                trace_push      = 1'b1;
                trace_evt.kind  = TGEN_EV_DONE;  trace_evt.dir = 1'b0;
                trace_evt.op_id = axi_rid;
                trace_evt.resp  = axi_rresp;
            end else if (tgen_b_done) begin
                trace_push      = 1'b1;
                trace_evt.kind  = TGEN_EV_DONE;  trace_evt.dir = 1'b1;
                trace_evt.op_id = axi_bid;
                trace_evt.resp  = axi_bresp;
            end
        end
    end

endmodule : traffic_generator_engine
