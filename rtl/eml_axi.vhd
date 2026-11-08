-- -----------------------------------------------------------------------------
-- eml_axi.vhd - AXI wrapper of the EML master formula (eml_master) for the Zynq PS
--
--   AXI4-Lite slave (registers, below), AXI4-Stream in / out (to/from AXI DMA):
--     s_axis_tdata(63:0) = y & x      (var 1 in 63:32, var 0 in 31:0), tlast passed through
--     m_axis_tdata(63:0) = 0 & zp & z (z in 31:0, phase bit in 32),     tlast of the sample
--
--   eml_master cannot stall, so the output goes through a FIFO and the input is
--   credit based: a sample is only accepted if its result is guaranteed to find a
--   free FIFO entry (in flight + FIFO <= G_FIFO_DEPTH). With m_axis_tready = 1 the
--   wrapper runs at 1 sample / clock; backpressure throttles s_axis_tready.
--
--   Register map (32 bit, byte addresses):
--     0x00 ID       RO  0x454D4C01 ("EML", version 1)
--     0x04 PARAMS   RO  [3:0] depth, [7:4] num vars, [8] phase, [31:16] latency (cycles)
--     0x08 CTRL     WO  bit0 = clear counters, bit1 = soft reset (pipeline + FIFO), self clearing
--     0x0C STATUS   RO  [15:0] samples in flight + in FIFO, [16] s_axis_tready, [17] m_axis_tvalid
--     0x10 IN_CNT   RO  accepted input samples
--     0x14 OUT_CNT  RO  delivered output samples
--     0x20 + 4k CFGk RW config bits [32k+31 : 32k] (eml_master i_cfg). The config becomes
--                       active when the LAST config word is written (write low words first);
--                       it is sampled with every input sample, so change it between packets.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;

entity eml_axi is
    generic (
        G_DEPTH      : positive := 4;
        G_NUM_VARS   : positive := 2;      -- 1 or 2 (64-bit input stream)
        G_PHASE      : boolean  := true;
        G_FIFO_DEPTH : positive := 256     -- power of 2, > latency for full throughput
    );
    port (
        aclk          : in  std_logic;
        aresetn       : in  std_logic;
        -- AXI4-Lite slave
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
        -- AXI4-Stream slave (from DMA MM2S)
        s_axis_tdata  : in  std_logic_vector(63 downto 0);
        s_axis_tkeep  : in  std_logic_vector(7 downto 0);
        s_axis_tlast  : in  std_logic;
        s_axis_tvalid : in  std_logic;
        s_axis_tready : out std_logic;
        -- AXI4-Stream master (to DMA S2MM)
        m_axis_tdata  : out std_logic_vector(63 downto 0);
        m_axis_tkeep  : out std_logic_vector(7 downto 0);
        m_axis_tlast  : out std_logic;
        m_axis_tvalid : out std_logic;
        m_axis_tready : in  std_logic
    );
end entity eml_axi;

architecture rtl of eml_axi is


    constant CFGW   : positive := eml_cfg_width(G_DEPTH, G_NUM_VARS);
    constant NCFG   : positive := (CFGW + 31) / 32;               -- config words
    constant LAT    : positive := eml_master_latency(G_DEPTH);
    constant FIFO_W : positive := 34;                             -- last & zp & z
    constant AW     : positive := 8;                              -- FIFO address bits (max)

    function clog2(v : positive) return natural is
        variable r : natural := 0;
    begin
        while 2 ** r < v loop
            r := r + 1;
        end loop;
        return r;
    end function clog2;

    constant FA : natural := clog2(G_FIFO_DEPTH);

    -- registers
    type t_cfg_words is array (0 to NCFG - 1) of std_logic_vector(31 downto 0);
    signal cfg_shadow : t_cfg_words := (others => (others => '0'));
    signal cfg_active : std_logic_vector(CFGW - 1 downto 0) := (others => '0');
    signal in_cnt     : unsigned(31 downto 0) := (others => '0');
    signal out_cnt    : unsigned(31 downto 0) := (others => '0');
    signal clr_cnt    : std_logic := '0';
    signal soft_rst   : std_logic := '0';

    -- AXI-Lite handshake state
    signal bvalid     : std_logic := '0';
    signal rvalid     : std_logic := '0';
    signal rdata      : std_logic_vector(31 downto 0) := (others => '0');

    -- datapath
    signal rst        : std_logic;
    signal used       : unsigned(FA downto 0) := (others => '0');  -- in flight + FIFO
    signal in_ready   : std_logic;
    signal in_acc     : std_logic;
    signal in_valid_r : std_logic := '0';
    signal in_vars_r  : std_logic_vector(32 * G_NUM_VARS - 1 downto 0);
    signal in_last_r  : std_logic_vector(0 downto 0);
    signal last_d     : std_logic_vector(0 downto 0);
    signal z_valid    : std_logic;
    signal z          : std_logic_vector(31 downto 0);
    signal zp         : std_logic;

    -- output FIFO (distributed RAM, asynchronous read = first word fall through)
    type t_fifo is array (0 to 2 ** FA - 1) of std_logic_vector(FIFO_W - 1 downto 0);
    signal fifo       : t_fifo;
    signal wr_ptr     : unsigned(FA - 1 downto 0) := (others => '0');
    signal rd_ptr     : unsigned(FA - 1 downto 0) := (others => '0');
    signal fill       : unsigned(FA downto 0) := (others => '0');
    signal out_valid  : std_logic;
    signal out_pop    : std_logic;
    signal fifo_dout  : std_logic_vector(FIFO_W - 1 downto 0);
    attribute ram_style : string;
    attribute ram_style of fifo : signal is "distributed";

begin

    assert G_NUM_VARS <= 2 report "eml_axi: the 64-bit input stream carries at most 2 variables" severity failure;
    assert 2 ** FA = G_FIFO_DEPTH and FA <= AW report "eml_axi: G_FIFO_DEPTH must be a power of 2 <= 256"
        severity failure;
    assert G_FIFO_DEPTH > LAT + 4 report "eml_axi: FIFO smaller than the latency limits throughput"
        severity warning;

    rst <= (not aresetn) or soft_rst;

    -- ------------------------------------------------------------------------
    -- AXI4-Lite: one outstanding write and read, aw and w taken together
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
        variable widx : natural;
        variable ridx : natural;
        variable word : std_logic_vector(31 downto 0);
    begin
        if rising_edge(aclk) then
            clr_cnt  <= '0';
            soft_rst <= '0';

            -- write
            if bvalid = '1' and s_axi_bready = '1' then
                bvalid <= '0';
            end if;
            if s_axi_awvalid = '1' and s_axi_wvalid = '1' and bvalid = '0' then
                bvalid <= '1';
                widx   := to_integer(unsigned(s_axi_awaddr(7 downto 2)));
                if widx = 2 then                                   -- CTRL
                    clr_cnt  <= s_axi_wdata(0);
                    soft_rst <= s_axi_wdata(1);
                elsif widx >= 8 and widx < 8 + NCFG then           -- CFGk
                    word := cfg_shadow(widx - 8);
                    for b in 0 to 3 loop
                        if s_axi_wstrb(b) = '1' then
                            word(8 * b + 7 downto 8 * b) := s_axi_wdata(8 * b + 7 downto 8 * b);
                        end if;
                    end loop;
                    cfg_shadow(widx - 8) <= word;
                    if widx = 8 + NCFG - 1 then                    -- last word: activate
                        for k in 0 to NCFG - 1 loop
                            for b in 0 to 31 loop
                                if 32 * k + b < CFGW then
                                    if k = NCFG - 1 then
                                        cfg_active(32 * k + b) <= word(b);
                                    else
                                        cfg_active(32 * k + b) <= cfg_shadow(k)(b);
                                    end if;
                                end if;
                            end loop;
                        end loop;
                    end if;
                end if;
            end if;

            -- read
            if rvalid = '1' and s_axi_rready = '1' then
                rvalid <= '0';
            end if;
            if s_axi_arvalid = '1' and rvalid = '0' then
                rvalid <= '1';
                ridx   := to_integer(unsigned(s_axi_araddr(7 downto 2)));
                rdata  <= (others => '0');
                case ridx is
                    when 0 => rdata <= x"454D4C01";
                    when 1 =>
                        rdata(3 downto 0)   <= std_logic_vector(to_unsigned(G_DEPTH, 4));
                        rdata(7 downto 4)   <= std_logic_vector(to_unsigned(G_NUM_VARS, 4));
                        rdata(8)            <= '1' when G_PHASE else '0';
                        rdata(31 downto 16) <= std_logic_vector(to_unsigned(LAT, 16));
                    when 3 =>
                        rdata(FA downto 0) <= std_logic_vector(used);
                        rdata(16)          <= in_ready;
                        rdata(17)          <= out_valid;
                    when 4 => rdata <= std_logic_vector(in_cnt);
                    when 5 => rdata <= std_logic_vector(out_cnt);
                    when others =>
                        if ridx >= 8 and ridx < 8 + NCFG then
                            rdata <= cfg_shadow(ridx - 8);
                        end if;
                end case;
            end if;

            if aresetn = '0' then
                bvalid <= '0';
                rvalid <= '0';
            end if;
        end if;
    end process p_axil;

    -- ------------------------------------------------------------------------
    -- input: credit check, input register
    -- ------------------------------------------------------------------------
    in_ready      <= '1' when used < G_FIFO_DEPTH and rst = '0' else '0';
    s_axis_tready <= in_ready;
    in_acc        <= s_axis_tvalid and in_ready;

    p_in : process (aclk)
    begin
        if rising_edge(aclk) then
            in_valid_r   <= in_acc;
            in_vars_r    <= s_axis_tdata(32 * G_NUM_VARS - 1 downto 0);
            in_last_r(0) <= s_axis_tlast;
            if rst = '1' then
                in_valid_r <= '0';
            end if;
        end if;
    end process p_in;

    u_master : entity work.eml_master
        generic map (G_DEPTH => G_DEPTH, G_NUM_VARS => G_NUM_VARS, G_PHASE => G_PHASE)
        port map (clk => aclk, rst => rst, i_valid => in_valid_r, i_vars => in_vars_r, i_cfg => cfg_active,
                  o_valid => z_valid, o_z => z, o_zp => zp);

    u_last_delay : entity work.delay_line
        generic map (G_WIDTH => 1, G_DEPTH => LAT)
        port map (clk => aclk, d => in_last_r, q => last_d);

    -- ------------------------------------------------------------------------
    -- output FIFO + credit counter
    -- ------------------------------------------------------------------------
    out_valid     <= '1' when fill /= 0 else '0';
    out_pop       <= out_valid and m_axis_tready;
    fifo_dout     <= fifo(to_integer(rd_ptr));
    m_axis_tvalid <= out_valid;
    m_axis_tdata  <= (63 downto 33 => '0') & fifo_dout(32 downto 0);
    m_axis_tlast  <= fifo_dout(33);
    m_axis_tkeep  <= (others => '1');

    p_fifo : process (aclk)
    begin
        if rising_edge(aclk) then
            if z_valid = '1' then
                fifo(to_integer(wr_ptr)) <= last_d(0) & zp & z;
                wr_ptr <= wr_ptr + 1;
            end if;
            if out_pop = '1' then
                rd_ptr <= rd_ptr + 1;
            end if;
            if z_valid = '1' and out_pop = '0' then
                fill <= fill + 1;
            elsif z_valid = '0' and out_pop = '1' then
                fill <= fill - 1;
            end if;
            if in_acc = '1' and out_pop = '0' then
                used <= used + 1;
            elsif in_acc = '0' and out_pop = '1' then
                used <= used - 1;
            end if;

            if clr_cnt = '1' or aresetn = '0' then
                in_cnt  <= (others => '0');
                out_cnt <= (others => '0');
            else
                if in_acc = '1' then
                    in_cnt <= in_cnt + 1;
                end if;
                if out_pop = '1' then
                    out_cnt <= out_cnt + 1;
                end if;
            end if;

            if rst = '1' then
                wr_ptr <= (others => '0');
                rd_ptr <= (others => '0');
                fill   <= (others => '0');
                used   <= (others => '0');
            end if;
        end if;
    end process p_fifo;

end architecture rtl;
