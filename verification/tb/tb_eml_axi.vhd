-- -----------------------------------------------------------------------------
-- tb_eml_axi.vhd - eml_axi (AXI4-Lite + AXI4-Stream wrapper) against the C++ model
--
--   * config: first field of the vector file, written via AXI4-Lite (CFG words),
--     ID / PARAMS / IN_CNT / OUT_CNT read back and checked
--   * input stream with random gaps (G_GAP_PCT), tlast every G_PACKET samples
--   * output stream with random backpressure (tready low G_STALL_PCT % of cycles)
--   * every result checked in order (z, zp, tlast), throughput reported
-- Vector line (fp32_model master vectors --cfg=...): "<cfg> <x> <y> <z> <zp>"
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;

use std.textio.all;

use work.eml_pkg.all;

entity tb_eml_axi is
    generic (
        G_VECTORS   : string  := "vectors.txt";
        G_GAP_PCT   : natural := 10;
        G_STALL_PCT : natural := 30;
        G_PACKET    : positive := 16
    );
end entity tb_eml_axi;

architecture sim of tb_eml_axi is

    constant CLK_PERIOD : time     := 5 ns;
    constant DEPTH      : positive := 4;
    constant NV         : positive := 2;
    constant CFGW       : positive := eml_cfg_width(DEPTH, NV);
    constant CFGW4      : positive := ((CFGW + 3) / 4) * 4;
    constant NCFG       : positive := (CFGW + 31) / 32;

    signal aclk    : std_logic := '0';
    signal aresetn : std_logic := '0';

    signal awaddr  : std_logic_vector(7 downto 0) := (others => '0');
    signal awvalid : std_logic := '0';
    signal awready : std_logic;
    signal wdata   : std_logic_vector(31 downto 0) := (others => '0');
    signal wvalid  : std_logic := '0';
    signal wready  : std_logic;
    signal bvalid  : std_logic;
    signal bready  : std_logic := '0';
    signal araddr  : std_logic_vector(7 downto 0) := (others => '0');
    signal arvalid : std_logic := '0';
    signal arready : std_logic;
    signal rdata   : std_logic_vector(31 downto 0);
    signal rvalid  : std_logic;
    signal rready  : std_logic := '0';
    signal bresp, rresp : std_logic_vector(1 downto 0);

    signal s_tdata  : std_logic_vector(63 downto 0) := (others => '0');
    signal s_tlast  : std_logic := '0';
    signal s_tvalid : std_logic := '0';
    signal s_tready : std_logic;
    signal m_tdata  : std_logic_vector(63 downto 0);
    signal m_tkeep  : std_logic_vector(7 downto 0);
    signal m_tlast  : std_logic;
    signal m_tvalid : std_logic;
    signal m_tready : std_logic := '0';

    signal cfg_done : boolean := false;
    signal in_done  : boolean := false;
    signal out_done : boolean := false;
    signal regs_ok  : boolean := false;
    signal n_in     : natural := 0;
    signal n_cycles : natural := 0;

    -- read the config hex of the first vector line
    impure function first_cfg return std_logic_vector is
        file     f   : text;
        variable l   : line;
        variable cfg : std_logic_vector(CFGW4 - 1 downto 0);
    begin
        file_open(f, G_VECTORS, read_mode);
        readline(f, l);
        hread(l, cfg);
        file_close(f);
        return cfg;
    end function first_cfg;

begin

    aclk <= not aclk after CLK_PERIOD / 2;

    dut : entity work.eml_axi
        port map (
            aclk => aclk, aresetn => aresetn,
            s_axi_awaddr => awaddr, s_axi_awprot => "000", s_axi_awvalid => awvalid, s_axi_awready => awready,
            s_axi_wdata => wdata, s_axi_wstrb => "1111", s_axi_wvalid => wvalid, s_axi_wready => wready,
            s_axi_bresp => bresp, s_axi_bvalid => bvalid, s_axi_bready => bready,
            s_axi_araddr => araddr, s_axi_arprot => "000", s_axi_arvalid => arvalid, s_axi_arready => arready,
            s_axi_rdata => rdata, s_axi_rresp => rresp, s_axi_rvalid => rvalid, s_axi_rready => rready,
            s_axis_tdata => s_tdata, s_axis_tkeep => x"FF", s_axis_tlast => s_tlast, s_axis_tvalid => s_tvalid,
            s_axis_tready => s_tready,
            m_axis_tdata => m_tdata, m_axis_tkeep => m_tkeep, m_axis_tlast => m_tlast, m_axis_tvalid => m_tvalid,
            m_axis_tready => m_tready);

    -- ------------------------------------------------------------------------
    -- AXI4-Lite master: config + register checks
    -- ------------------------------------------------------------------------
    p_ctrl : process
        procedure axi_write(addr : natural; data : std_logic_vector(31 downto 0)) is
        begin
            awaddr  <= std_logic_vector(to_unsigned(addr, 8));
            wdata   <= data;
            awvalid <= '1';
            wvalid  <= '1';
            bready  <= '1';
            loop
                wait until rising_edge(aclk);
                exit when awready = '1';
            end loop;
            awvalid <= '0';
            wvalid  <= '0';
            loop
                exit when bvalid = '1';
                wait until rising_edge(aclk);
            end loop;
            wait until rising_edge(aclk);
            bready <= '0';
        end procedure axi_write;

        procedure axi_read(addr : natural; data : out std_logic_vector(31 downto 0)) is
        begin
            araddr  <= std_logic_vector(to_unsigned(addr, 8));
            arvalid <= '1';
            rready  <= '1';
            loop
                wait until rising_edge(aclk);
                exit when arready = '1';
            end loop;
            arvalid <= '0';
            loop
                exit when rvalid = '1';
                wait until rising_edge(aclk);
            end loop;
            data := rdata;
            wait until rising_edge(aclk);
            rready <= '0';
        end procedure axi_read;

        constant cfg : std_logic_vector(CFGW4 - 1 downto 0) := first_cfg;
        variable cw  : std_logic_vector(NCFG * 32 - 1 downto 0) := (others => '0');
        variable d   : std_logic_vector(31 downto 0);
        variable err : natural := 0;
    begin
        wait for 5 * CLK_PERIOD;
        wait until rising_edge(aclk);
        aresetn <= '1';
        wait until rising_edge(aclk);

        axi_read(16#00#, d);
        if d /= x"454D4C01" then report "ID wrong: " & to_hstring(d) severity error; err := err + 1; end if;
        axi_read(16#04#, d);
        report "PARAMS = " & to_hstring(d) & " (latency " & integer'image(to_integer(unsigned(d(31 downto 16)))) & ")";

        cw(CFGW - 1 downto 0) := cfg(CFGW - 1 downto 0);
        for k in 0 to NCFG - 1 loop                 -- low words first, the last one activates
            axi_write(16#20# + 4 * k, cw(32 * k + 31 downto 32 * k));
        end loop;
        for k in 0 to NCFG - 1 loop
            axi_read(16#20# + 4 * k, d);
            if d /= cw(32 * k + 31 downto 32 * k) then report "CFG readback wrong" severity error; err := err + 1; end if;
        end loop;
        report "config written: " & to_hstring(cfg);
        cfg_done <= true;

        wait until out_done;                        -- all results consumed
        axi_read(16#10#, d);
        if to_integer(unsigned(d)) /= n_in then report "IN_CNT wrong: " & to_hstring(d) severity error; err := err + 1; end if;
        axi_read(16#14#, d);
        if to_integer(unsigned(d)) /= n_in then report "OUT_CNT wrong: " & to_hstring(d) severity error; err := err + 1; end if;
        if err /= 0 then report "register checks FAILED" severity failure; end if;
        report "register checks ok (IN_CNT = OUT_CNT = " & integer'image(n_in) & ")";
        regs_ok <= true;
        wait;
    end process p_ctrl;

    -- ------------------------------------------------------------------------
    -- input stream
    -- ------------------------------------------------------------------------
    p_drive : process
        file     f      : text;
        variable l      : line;
        variable cfg    : std_logic_vector(CFGW4 - 1 downto 0);
        variable x, y   : std_logic_vector(31 downto 0);
        variable s1, s2 : positive := 3;
        variable r      : real;
        variable n      : natural := 0;
        variable t0     : time;
    begin
        wait until cfg_done;
        wait until rising_edge(aclk);
        file_open(f, G_VECTORS, read_mode);
        t0 := now;
        while not endfile(f) loop
            readline(f, l);
            hread(l, cfg);
            hread(l, x);
            hread(l, y);
            loop
                uniform(s1, s2, r);
                exit when r * 100.0 >= real(G_GAP_PCT);
                s_tvalid <= '0';
                wait until rising_edge(aclk);
            end loop;
            s_tdata  <= y & x;
            s_tlast  <= '1' when (n mod G_PACKET) = G_PACKET - 1 or endfile(f) else '0';
            s_tvalid <= '1';
            loop
                wait until rising_edge(aclk);
                exit when s_tready = '1';
            end loop;
            n := n + 1;
        end loop;
        s_tvalid <= '0';
        file_close(f);
        n_in    <= n;
        in_done <= true;
        wait;
    end process p_drive;

    -- ------------------------------------------------------------------------
    -- output stream: random backpressure + checker
    -- ------------------------------------------------------------------------
    p_ready : process (aclk)
        variable s1, s2 : positive := 11;
        variable r      : real;
    begin
        if rising_edge(aclk) then
            uniform(s1, s2, r);
            m_tready <= '1' when r * 100.0 >= real(G_STALL_PCT) else '0';
        end if;
    end process p_ready;

    p_check : process
        file     f       : text;
        variable l       : line;
        variable cfg     : std_logic_vector(CFGW4 - 1 downto 0);
        variable x, y, z : std_logic_vector(31 downto 0);
        variable zp      : std_logic_vector(3 downto 0);
        variable n_out   : natural := 0;
        variable n_err   : natural := 0;
        variable exp_last : std_logic;
        variable t0      : time := 0 ns;
    begin
        wait until cfg_done;
        file_open(f, G_VECTORS, read_mode);
        loop
            wait until rising_edge(aclk);
            if m_tvalid = '1' and m_tready = '1' then
                if t0 = 0 ns then t0 := now; end if;
                readline(f, l);
                hread(l, cfg);
                hread(l, x);
                hread(l, y);
                hread(l, z);
                hread(l, zp);
                exp_last := '1' when (n_out mod G_PACKET) = G_PACKET - 1 or endfile(f) else '0';
                if m_tdata(31 downto 0) /= z or m_tdata(32) /= zp(0) or m_tlast /= exp_last or
                   m_tdata(63 downto 33) /= (63 downto 33 => '0') then
                    n_err := n_err + 1;
                    if n_err <= 20 then
                        report "MISMATCH #" & integer'image(n_out) & " x=" & to_hstring(x) & " y=" & to_hstring(y) &
                               " got=" & to_hstring(m_tdata) & " last=" & std_logic'image(m_tlast) &
                               " exp=" & to_hstring(z) & "/" & to_hstring(zp) severity error;
                    end if;
                end if;
                n_out := n_out + 1;
                exit when endfile(f);
            end if;
        end loop;
        file_close(f);
        report "eml_axi: results " & integer'image(n_out) & ", mismatches " & integer'image(n_err) &
               ", output cycles/sample " & real'image(real((now - t0) / CLK_PERIOD) / real(n_out));
        wait for 4 * CLK_PERIOD;
        out_done <= true;
        wait until regs_ok for 1 ms;
        if n_err = 0 and n_out = n_in and regs_ok then
            report "SIMULATION PASSED";
        else
            report "SIMULATION FAILED" severity failure;
        end if;
        std.env.finish;
    end process p_check;

end architecture sim;
