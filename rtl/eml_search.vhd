-- -----------------------------------------------------------------------------
-- eml_search.vhd - on-chip symbolic-regression engine around eml_master
--
-- Dataset (x, y, t) and a batch of candidate configurations live in BRAM, both
-- loaded over AXI4-Lite. START evaluates every candidate on every sample, back
-- to back at 1 sample / clock (eml_master takes a new config with every sample):
--     for c in 0 .. N_CFGS-1:  for s in 0 .. N_SAMPLES-1:  z = master(cfg[c], x[s], y[s])
-- and scores z against t[s] without division (bit-exact to `fp32_model search`):
--     exact = z == t (bit pattern), d = |z - t| (fp32_sub), d_ok = d finite
--     q     = exact ? 24 : d_ok ? clamp(e(t) - e(d), 0, 24) : 0   ("correct bits")
--     hit   = exact | (d_ok & d <= |t| * 2^-TOL)                   (bit-pattern compare)
--     MODE.strict: a result with phase bit (z + i*pi) never matches
-- Per candidate: HITS = sum(hit), QSUM = sum(q) -> result BRAM; the best candidate
-- (max QSUM, then max HITS, first wins) is tracked in hardware.
--
-- Register map (32 bit, byte addresses):
--   0x00 ID        RO 0x454D5301          0x04 PARAMS RO [3:0] depth [7:4] vars
--                                                        [11:8] log2 samples [15:12] log2 cfgs
--                                                        [31:16] engine latency (cycles)
--   0x08 CTRL      WO bit0 start, bit1 soft reset (self clearing)
--   0x0C STATUS    RO bit0 busy, bit1 done (cleared by start)
--   0x10 N_SAMPLES RW   0x14 N_CFGS RW   0x18 TOL RW [4:0]   0x1C MODE RW bit0 strict
--   0x20 DATA_ADDR RW   0x24 DATA_X WO   0x28 DATA_Y WO   0x2C DATA_T WO (writes sample, ADDR+1)
--   0x30 CFG_ADDR  RW   0x34 CFG_LO WO   0x38 CFG_HI WO (writes config, ADDR+1)
--   0x3C RES_ADDR  RW   0x40 RES_HITS RO 0x44 RES_QSUM RO   (result of candidate RES_ADDR;
--                                                            read >= 2 cycles after setting it)
--   0x48 BEST_IDX  RO   0x4C BEST_QSUM RO 0x50 BEST_HITS RO  0x54 CYCLES RO (last run)
-- o_irq = STATUS.done (level).
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;

entity eml_search is
    generic (
        G_DEPTH        : positive := 4;
        G_LOG2_SAMPLES : positive := 12;   -- dataset size 2^n
        G_LOG2_CFGS    : positive := 12    -- candidates per batch 2^n
    );
    port (
        aclk          : in  std_logic;
        aresetn       : in  std_logic;
        s_axi_awaddr  : in  std_logic_vector(7 downto 0);
        s_axi_awprot  : in  std_logic_vector(2 downto 0);
        s_axi_awvalid : in  std_logic;
        s_axi_awready : out std_logic;
        s_axi_wdata   : in  std_logic_vector(31 downto 0);
        s_axi_wstrb   : in  std_logic_vector(3 downto 0);
        s_axi_wvalid  : in  std_logic;
        s_axi_wready  : out std_logic;
        s_axi_bresp   : out std_logic_vector(1 downto 0);
        s_axi_bvalid  : out std_logic;
        s_axi_bready  : in  std_logic;
        s_axi_araddr  : in  std_logic_vector(7 downto 0);
        s_axi_arprot  : in  std_logic_vector(2 downto 0);
        s_axi_arvalid : in  std_logic;
        s_axi_arready : out std_logic;
        s_axi_rdata   : out std_logic_vector(31 downto 0);
        s_axi_rresp   : out std_logic_vector(1 downto 0);
        s_axi_rvalid  : out std_logic;
        s_axi_rready  : in  std_logic;
        o_irq         : out std_logic
    );
end entity eml_search;

architecture rtl of eml_search is

    constant NV    : positive := 2;
    constant CFGW  : positive := eml_cfg_width(G_DEPTH, NV);
    constant LAT   : positive := eml_master_latency(G_DEPTH);
    constant SA    : positive := G_LOG2_SAMPLES;
    constant CA    : positive := G_LOG2_CFGS;
    constant SB    : positive := 32 + 1 + 1 + CA;               -- side band: t, first, last, cidx
    constant ENG_LAT : positive := 3 + LAT + C_SUB_FP32_LATENCY + 2;   -- a, b, c stages + master + sub + score/acc

    -- memories (simple dual port, inferred BRAM)
    type t_data_mem is array (0 to 2 ** SA - 1) of std_logic_vector(95 downto 0);
    type t_cfg_mem  is array (0 to 2 ** CA - 1) of std_logic_vector(CFGW - 1 downto 0);
    type t_res_mem  is array (0 to 2 ** CA - 1) of std_logic_vector(47 downto 0);
    signal data_mem : t_data_mem;
    signal cfg_mem  : t_cfg_mem;
    signal res_mem  : t_res_mem;
    attribute ram_style : string;
    attribute ram_style of data_mem : signal is "block";
    attribute ram_style of cfg_mem  : signal is "block";
    attribute ram_style of res_mem  : signal is "block";

    -- registers
    signal n_samples : unsigned(SA downto 0) := to_unsigned(1, SA + 1);
    signal n_cfgs    : unsigned(CA downto 0) := to_unsigned(1, CA + 1);
    signal tol       : unsigned(4 downto 0)  := to_unsigned(16, 5);
    signal strict    : std_logic := '0';
    signal data_addr : unsigned(SA - 1 downto 0) := (others => '0');
    signal cfg_addr  : unsigned(CA - 1 downto 0) := (others => '0');
    signal res_addr  : unsigned(CA - 1 downto 0) := (others => '0');
    signal data_x, data_y, cfg_lo : std_logic_vector(31 downto 0) := (others => '0');
    signal data_we   : std_logic := '0';
    signal data_wd   : std_logic_vector(95 downto 0);
    signal data_wa   : unsigned(SA - 1 downto 0);
    signal cfg_we    : std_logic := '0';
    signal cfg_wd    : std_logic_vector(CFGW - 1 downto 0);
    signal cfg_wa    : unsigned(CA - 1 downto 0);
    signal res_rd    : std_logic_vector(47 downto 0);
    signal start     : std_logic := '0';
    signal soft_rst  : std_logic := '0';
    signal busy      : std_logic := '0';
    signal done      : std_logic := '0';
    signal cycles    : unsigned(31 downto 0) := (others => '0');
    signal bvalid, rvalid : std_logic := '0';
    signal rdata     : std_logic_vector(31 downto 0) := (others => '0');
    signal rst       : std_logic;

    -- issue (stage a = BRAM output registers + flags sampled at the same edge)
    signal issuing   : std_logic := '0';
    signal s_cnt     : unsigned(SA - 1 downto 0) := (others => '0');
    signal c_cnt     : unsigned(CA - 1 downto 0) := (others => '0');
    signal a_valid   : std_logic := '0';
    signal a_first, a_last : std_logic := '0';
    signal a_cidx    : unsigned(CA - 1 downto 0) := (others => '0');
    signal a_data    : std_logic_vector(95 downto 0);
    signal a_cfg     : std_logic_vector(CFGW - 1 downto 0);
    -- stage b: BRAM output registers (absorbed into the RAMB DO_REG), stage c: fabric copies
    -- that Vivado may replicate for the fan-out into the 15 nodes (timing at 200 MHz)
    signal b_valid, b_first, b_last : std_logic := '0';
    signal b_cidx    : unsigned(CA - 1 downto 0) := (others => '0');
    signal b_data    : std_logic_vector(95 downto 0);
    signal b_cfg     : std_logic_vector(CFGW - 1 downto 0);
    signal c_valid, c_first, c_last : std_logic := '0';
    signal c_cidx    : unsigned(CA - 1 downto 0) := (others => '0');
    signal c_data    : std_logic_vector(95 downto 0);
    signal c_cfg     : std_logic_vector(CFGW - 1 downto 0);
    attribute shreg_extract : string;
    attribute max_fanout    : integer;
    attribute shreg_extract of b_data : signal is "no";
    attribute shreg_extract of b_cfg  : signal is "no";
    attribute shreg_extract of c_data : signal is "no";
    attribute shreg_extract of c_cfg  : signal is "no";
    attribute max_fanout of c_data    : signal is 8;
    attribute max_fanout of c_cfg     : signal is 8;

    -- evaluation + scoring
    signal sb_in, sb_out     : std_logic_vector(SB - 1 downto 0);
    signal m_valid, m_zp     : std_logic;
    signal m_z               : std_logic_vector(31 downto 0);
    signal e0_t              : std_logic_vector(31 downto 0);
    signal s2_in, s2_out     : std_logic_vector(1 + 1 + 8 + 31 + 1 + 1 + CA - 1 downto 0);
    signal d_valid           : std_logic;
    signal d                 : std_logic_vector(31 downto 0);
    signal e1_valid, e1_first, e1_last, e1_hit : std_logic := '0';
    signal e1_q              : unsigned(4 downto 0) := (others => '0');
    signal e1_cidx           : unsigned(CA - 1 downto 0) := (others => '0');
    signal acc_hits          : unsigned(15 downto 0) := (others => '0');
    signal acc_q             : unsigned(31 downto 0) := (others => '0');
    signal res_we            : std_logic := '0';
    signal res_wa            : unsigned(CA - 1 downto 0);
    signal res_wd            : std_logic_vector(47 downto 0);
    signal best_idx          : unsigned(CA - 1 downto 0) := (others => '0');
    signal best_q            : unsigned(31 downto 0) := (others => '0');
    signal best_h            : unsigned(15 downto 0) := (others => '0');
    signal best_any          : std_logic := '0';
    signal n_done            : unsigned(CA downto 0) := (others => '0');

begin

    rst   <= (not aresetn) or soft_rst;
    o_irq <= done;

    -- ------------------------------------------------------------------------
    -- AXI4-Lite (one outstanding write / read, aw and w together)
    -- ------------------------------------------------------------------------
    s_axi_awready <= s_axi_awvalid and s_axi_wvalid and not bvalid;
    s_axi_wready  <= s_axi_awvalid and s_axi_wvalid and not bvalid;
    s_axi_bresp   <= "00";
    s_axi_bvalid  <= bvalid;
    s_axi_arready <= s_axi_arvalid and not rvalid;
    s_axi_rresp   <= "00";
    s_axi_rvalid  <= rvalid;
    s_axi_rdata   <= rdata;

    p_axil : process (aclk)
        variable widx, ridx : natural;
        variable cfg64      : std_logic_vector(63 downto 0);
    begin
        if rising_edge(aclk) then
            start    <= '0';
            soft_rst <= '0';
            data_we  <= '0';
            cfg_we   <= '0';
            if bvalid = '1' and s_axi_bready = '1' then
                bvalid <= '0';
            end if;
            if s_axi_awvalid = '1' and s_axi_wvalid = '1' and bvalid = '0' then
                bvalid <= '1';
                widx   := to_integer(unsigned(s_axi_awaddr(7 downto 2)));
                case widx is
                    when 16#02# => start <= s_axi_wdata(0); soft_rst <= s_axi_wdata(1);
                    when 16#04# => n_samples <= unsigned(s_axi_wdata(SA downto 0));
                    when 16#05# => n_cfgs <= unsigned(s_axi_wdata(CA downto 0));
                    when 16#06# => tol <= unsigned(s_axi_wdata(4 downto 0));
                    when 16#07# => strict <= s_axi_wdata(0);
                    when 16#08# => data_addr <= unsigned(s_axi_wdata(SA - 1 downto 0));
                    when 16#09# => data_x <= s_axi_wdata;
                    when 16#0A# => data_y <= s_axi_wdata;
                    when 16#0B# =>
                        data_we   <= '1';
                        data_wa   <= data_addr;
                        data_wd   <= data_x & data_y & s_axi_wdata;          -- x(95:64) y(63:32) t(31:0)
                        data_addr <= data_addr + 1;
                    when 16#0C# => cfg_addr <= unsigned(s_axi_wdata(CA - 1 downto 0));
                    when 16#0D# => cfg_lo <= s_axi_wdata;
                    when 16#0E# =>
                        cfg_we   <= '1';
                        cfg_wa   <= cfg_addr;
                        cfg64    := s_axi_wdata & cfg_lo;
                        cfg_wd   <= cfg64(CFGW - 1 downto 0);
                        cfg_addr <= cfg_addr + 1;
                    when 16#0F# => res_addr <= unsigned(s_axi_wdata(CA - 1 downto 0));
                    when others => null;
                end case;
            end if;

            if rvalid = '1' and s_axi_rready = '1' then
                rvalid <= '0';
            end if;
            if s_axi_arvalid = '1' and rvalid = '0' then
                rvalid <= '1';
                ridx   := to_integer(unsigned(s_axi_araddr(7 downto 2)));
                rdata  <= (others => '0');
                case ridx is
                    when 16#00# => rdata <= x"454D5301";
                    when 16#01# =>
                        rdata(3 downto 0)   <= std_logic_vector(to_unsigned(G_DEPTH, 4));
                        rdata(7 downto 4)   <= std_logic_vector(to_unsigned(NV, 4));
                        rdata(11 downto 8)  <= std_logic_vector(to_unsigned(SA, 4));
                        rdata(15 downto 12) <= std_logic_vector(to_unsigned(CA, 4));
                        rdata(31 downto 16) <= std_logic_vector(to_unsigned(ENG_LAT, 16));
                    when 16#03# => rdata(0) <= busy; rdata(1) <= done;
                    when 16#04# => rdata(SA downto 0) <= std_logic_vector(n_samples);
                    when 16#05# => rdata(CA downto 0) <= std_logic_vector(n_cfgs);
                    when 16#06# => rdata(4 downto 0) <= std_logic_vector(tol);
                    when 16#07# => rdata(0) <= strict;
                    when 16#08# => rdata(SA - 1 downto 0) <= std_logic_vector(data_addr);
                    when 16#0C# => rdata(CA - 1 downto 0) <= std_logic_vector(cfg_addr);
                    when 16#0F# => rdata(CA - 1 downto 0) <= std_logic_vector(res_addr);
                    when 16#10# => rdata(15 downto 0) <= res_rd(47 downto 32);
                    when 16#11# => rdata <= res_rd(31 downto 0);
                    when 16#12# => rdata(CA - 1 downto 0) <= std_logic_vector(best_idx);
                    when 16#13# => rdata <= std_logic_vector(best_q);
                    when 16#14# => rdata(15 downto 0) <= std_logic_vector(best_h);
                    when 16#15# => rdata <= std_logic_vector(cycles);
                    when others => null;
                end case;
            end if;

            if aresetn = '0' then
                bvalid <= '0';
                rvalid <= '0';
            end if;
        end if;
    end process p_axil;

    -- ------------------------------------------------------------------------
    -- memories
    -- ------------------------------------------------------------------------
    p_data_mem : process (aclk)
    begin
        if rising_edge(aclk) then
            if data_we = '1' then
                data_mem(to_integer(data_wa)) <= data_wd;
            end if;
            a_data <= data_mem(to_integer(s_cnt));
        end if;
    end process p_data_mem;

    p_cfg_mem : process (aclk)
    begin
        if rising_edge(aclk) then
            if cfg_we = '1' then
                cfg_mem(to_integer(cfg_wa)) <= cfg_wd;
            end if;
            a_cfg <= cfg_mem(to_integer(c_cnt));
        end if;
    end process p_cfg_mem;

    p_res_mem : process (aclk)
    begin
        if rising_edge(aclk) then
            if res_we = '1' then
                res_mem(to_integer(res_wa)) <= res_wd;
            end if;
            res_rd <= res_mem(to_integer(res_addr));
        end if;
    end process p_res_mem;

    -- ------------------------------------------------------------------------
    -- issue: (c, s) counters; the BRAM outputs a_data / a_cfg are sampled at the
    -- same edge as the a_* flags; stages b (BRAM output register) and c (fabric,
    -- replicable) follow before eml_master
    -- ------------------------------------------------------------------------
    p_issue : process (aclk)
    begin
        if rising_edge(aclk) then
            a_valid <= issuing;
            a_first <= '1' when s_cnt = 0 else '0';
            a_last  <= '1' when s_cnt = n_samples - 1 else '0';
            a_cidx  <= c_cnt;
            if start = '1' and busy = '0' then
                issuing <= '1';
                s_cnt   <= (others => '0');
                c_cnt   <= (others => '0');
            elsif issuing = '1' then
                if s_cnt = n_samples - 1 then
                    s_cnt <= (others => '0');
                    if c_cnt = n_cfgs - 1 then
                        issuing <= '0';
                    else
                        c_cnt <= c_cnt + 1;
                    end if;
                else
                    s_cnt <= s_cnt + 1;
                end if;
            end if;
            if rst = '1' then
                issuing <= '0';
                a_valid <= '0';
            end if;
        end if;
    end process p_issue;

    p_stage : process (aclk)
    begin
        if rising_edge(aclk) then
            b_valid <= a_valid;  b_first <= a_first;  b_last <= a_last;  b_cidx <= a_cidx;
            b_data  <= a_data;   b_cfg   <= a_cfg;
            c_valid <= b_valid;  c_first <= b_first;  c_last <= b_last;  c_cidx <= b_cidx;
            c_data  <= b_data;   c_cfg   <= b_cfg;
            if rst = '1' then
                b_valid <= '0';
                c_valid <= '0';
            end if;
        end if;
    end process p_stage;

    u_master : entity work.eml_master
        generic map (G_DEPTH => G_DEPTH, G_NUM_VARS => NV, G_PHASE => true)
        port map (clk => aclk, rst => rst, i_valid => c_valid,
                  i_vars => c_data(63 downto 32) & c_data(95 downto 64),      -- var1 = y, var0 = x
                  i_cfg => c_cfg, o_valid => m_valid, o_z => m_z, o_zp => m_zp);

    -- side band (t, first, last, candidate index) along the master latency
    sb_in <= c_data(31 downto 0) & c_first & c_last & std_logic_vector(c_cidx);
    u_sb_delay : entity work.delay_line
        generic map (G_WIDTH => SB, G_DEPTH => LAT)
        port map (clk => aclk, d => sb_in, q => sb_out);
    e0_t <= sb_out(SB - 1 downto SB - 32);

    -- ------------------------------------------------------------------------
    -- scoring: d = z - t (fp32_sub) + everything else, aligned to the subtractor
    -- ------------------------------------------------------------------------
    u_sub : entity work.fp32_sub
        port map (clk => aclk, rst => rst, i_valid => m_valid, i_a => m_z, i_b => e0_t,
                  o_valid => d_valid, o_y => d);

    p_s2_in : process (all)
        variable invalid, exact : std_logic;
        variable ta, sh, diff   : unsigned(31 downto 0);
        variable thr            : unsigned(30 downto 0);
    begin
        invalid := strict and m_zp;
        exact   := '0';
        if m_z = e0_t and invalid = '0' then
            exact := '1';
        end if;
        ta   := '0' & unsigned(e0_t(30 downto 0));
        sh   := shift_left(resize(tol, 32), 23);
        diff := ta - sh;
        thr  := diff(30 downto 0);                       -- |t| * 2^-tol
        if diff(31) = '1' or diff = 0 then
            thr := (others => '0');
        end if;
        s2_in   <= invalid & exact & e0_t(30 downto 23) & std_logic_vector(thr) &
                   sb_out(CA + 1) & sb_out(CA) & sb_out(CA - 1 downto 0);               -- first, last, cidx
    end process p_s2_in;

    u_s2_delay : entity work.delay_line
        generic map (G_WIDTH => s2_in'length, G_DEPTH => C_SUB_FP32_LATENCY)
        port map (clk => aclk, d => s2_in, q => s2_out);

    p_score : process (aclk)
        variable invalid, exact, d_ok : std_logic;
        variable be_t, be_d           : integer range 0 to 255;
        variable thr                  : unsigned(30 downto 0);
        variable dq                   : integer;
        variable le                   : std_logic;
    begin
        if rising_edge(aclk) then
            invalid := s2_out(s2_out'high);
            exact   := s2_out(s2_out'high - 1);
            be_t    := to_integer(unsigned(s2_out(s2_out'high - 2 downto s2_out'high - 9)));
            thr     := unsigned(s2_out(s2_out'high - 10 downto CA + 2));
            be_d    := to_integer(unsigned(d(30 downto 23)));
            d_ok    := '0';
            if be_d /= 255 and invalid = '0' then
                d_ok := '1';
            end if;
            dq      := be_t - be_d;
            e1_valid <= d_valid;
            e1_first <= s2_out(CA + 1);
            e1_last  <= s2_out(CA);
            e1_cidx  <= unsigned(s2_out(CA - 1 downto 0));
            if exact = '1' then
                e1_q <= to_unsigned(24, 5);
            elsif d_ok = '1' then
                e1_q <= to_unsigned(minimum(24, maximum(0, dq)), 5);
            else
                e1_q <= (others => '0');
            end if;
            le     := '0';
            if unsigned(d(30 downto 0)) <= thr then
                le := '1';
            end if;
            e1_hit <= exact or (d_ok and le);
            if rst = '1' then
                e1_valid <= '0';
            end if;
        end if;
    end process p_score;

    -- ------------------------------------------------------------------------
    -- accumulate per candidate, write results, track the best, done
    -- ------------------------------------------------------------------------
    p_acc : process (aclk)
        variable h_new : unsigned(15 downto 0);
        variable q_new : unsigned(31 downto 0);
        variable rh    : unsigned(15 downto 0);
        variable rq    : unsigned(31 downto 0);
    begin
        if rising_edge(aclk) then
            res_we <= '0';
            if e1_valid = '1' then
                if e1_first = '1' then
                    h_new := (others => '0');
                    q_new := (others => '0');
                else
                    h_new := acc_hits;
                    q_new := acc_q;
                end if;
                if e1_hit = '1' then
                    h_new := h_new + 1;
                end if;
                q_new := q_new + resize(e1_q, 32);
                acc_hits <= h_new;
                acc_q    <= q_new;
                if e1_last = '1' then
                    res_we <= '1';
                    res_wa <= e1_cidx;
                    res_wd <= std_logic_vector(h_new) & std_logic_vector(q_new);
                end if;
            end if;

            -- one cycle later: best tracker + completion
            if res_we = '1' then
                rh := unsigned(res_wd(47 downto 32));
                rq := unsigned(res_wd(31 downto 0));
                if best_any = '0' or rq > best_q or (rq = best_q and rh > best_h) then
                    best_any <= '1';
                    best_q   <= rq;
                    best_h   <= rh;
                    best_idx <= res_wa;
                end if;
                n_done <= n_done + 1;
                if n_done + 1 = n_cfgs then
                    busy <= '0';
                    done <= '1';
                end if;
            end if;

            if busy = '1' then
                cycles <= cycles + 1;
            end if;
            if start = '1' and busy = '0' then
                busy     <= '1';
                done     <= '0';
                best_any <= '0';
                n_done   <= (others => '0');
                cycles   <= (others => '0');
            end if;
            if rst = '1' then
                busy   <= '0';
                done   <= '0';
                res_we <= '0';
            end if;
        end if;
    end process p_acc;

end architecture rtl;
