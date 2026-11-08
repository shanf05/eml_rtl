-- -----------------------------------------------------------------------------
-- tb_eml_search.vhd - eml_search (on-chip SR engine) against `fp32_model search gen`
--
-- Reads <dir>/params.txt, data.txt, cfgs.txt, expected.txt, loads dataset and
-- candidates over AXI4-Lite, runs the batch twice (restart check), compares every
-- (HITS, QSUM) and the BEST_* registers, and reports cycles vs. N * C.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use std.textio.all;

entity tb_eml_search is
    generic (
        G_DIR : string := "search"
    );
end entity tb_eml_search;

architecture sim of tb_eml_search is

    constant CLK_PERIOD : time := 5 ns;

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
    signal irq     : std_logic;

begin

    aclk <= not aclk after CLK_PERIOD / 2;

    dut : entity work.eml_search
        port map (
            aclk => aclk, aresetn => aresetn,
            s_axi_awaddr => awaddr, s_axi_awprot => "000", s_axi_awvalid => awvalid, s_axi_awready => awready,
            s_axi_wdata => wdata, s_axi_wstrb => "1111", s_axi_wvalid => wvalid, s_axi_wready => wready,
            s_axi_bresp => bresp, s_axi_bvalid => bvalid, s_axi_bready => bready,
            s_axi_araddr => araddr, s_axi_arprot => "000", s_axi_arvalid => arvalid, s_axi_arready => arready,
            s_axi_rdata => rdata, s_axi_rresp => rresp, s_axi_rvalid => rvalid, s_axi_rready => rready,
            o_irq => irq);

    p_main : process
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

        function u32(n : natural) return std_logic_vector is
        begin
            return std_logic_vector(to_unsigned(n, 32));
        end function u32;

        file     fp, fd, fc, fe : text;
        variable l         : line;
        variable n, c, tol, strict : integer;
        variable x, y, t   : std_logic_vector(31 downto 0);
        variable cfg       : std_logic_vector(63 downto 0);
        variable eh, eq    : std_logic_vector(31 downto 0);
        variable bi, bq, bh : std_logic_vector(31 downto 0);
        variable d         : std_logic_vector(31 downto 0);
        variable err       : natural := 0;
        variable cyc       : natural;
    begin
        file_open(fp, G_DIR & "/params.txt", read_mode);
        readline(fp, l);
        read(l, n); read(l, c); read(l, tol); read(l, strict);
        file_close(fp);

        wait for 5 * CLK_PERIOD;
        wait until rising_edge(aclk);
        aresetn <= '1';
        wait until rising_edge(aclk);

        axi_read(16#00#, d);
        if d /= x"454D5301" then report "ID wrong: " & to_hstring(d) severity error; err := err + 1; end if;
        axi_read(16#04#, d);
        report "PARAMS = " & to_hstring(d) & ", " & integer'image(n) & " samples, " & integer'image(c) &
               " candidates, tol 2^-" & integer'image(tol) & ", strict " & integer'image(strict);

        axi_write(16#10#, u32(n));
        axi_write(16#14#, u32(c));
        axi_write(16#18#, u32(tol));
        axi_write(16#1C#, u32(strict));

        -- dataset
        axi_write(16#20#, u32(0));
        file_open(fd, G_DIR & "/data.txt", read_mode);
        while not endfile(fd) loop
            readline(fd, l);
            hread(l, x); hread(l, y); hread(l, t);
            axi_write(16#24#, x);
            axi_write(16#28#, y);
            axi_write(16#2C#, t);
        end loop;
        file_close(fd);

        -- candidates
        axi_write(16#30#, u32(0));
        file_open(fc, G_DIR & "/cfgs.txt", read_mode);
        while not endfile(fc) loop
            readline(fc, l);
            hread(l, cfg);
            axi_write(16#34#, cfg(31 downto 0));
            axi_write(16#38#, cfg(63 downto 32));
        end loop;
        file_close(fc);
        report "dataset and candidates loaded";

        for run in 1 to 2 loop
            axi_write(16#08#, u32(1));                     -- START
            loop
                axi_read(16#0C#, d);
                exit when d(1) = '1' and d(0) = '0';
                wait for 100 * CLK_PERIOD;
            end loop;
            if irq /= '1' then report "irq not set at done" severity error; err := err + 1; end if;
            axi_read(16#54#, d);
            cyc := to_integer(unsigned(d));
            report "run " & integer'image(run) & ": " & integer'image(cyc) & " cycles for " & integer'image(n * c) &
                   " evaluations (" & real'image(real(cyc) / real(n * c)) & " cycles/eval)";

            file_open(fe, G_DIR & "/expected.txt", read_mode);
            for i in 0 to c - 1 loop
                readline(fe, l);
                hread(l, eh); hread(l, eq);
                axi_write(16#3C#, u32(i));
                axi_read(16#40#, d);
                if d /= eh then
                    err := err + 1;
                    if err <= 20 then
                        report "cand " & integer'image(i) & " HITS " & to_hstring(d) & " exp " & to_hstring(eh) severity error;
                    end if;
                end if;
                axi_read(16#44#, d);
                if d /= eq then
                    err := err + 1;
                    if err <= 20 then
                        report "cand " & integer'image(i) & " QSUM " & to_hstring(d) & " exp " & to_hstring(eq) severity error;
                    end if;
                end if;
            end loop;
            readline(fe, l);
            hread(l, bi); hread(l, bq); hread(l, bh);
            file_close(fe);
            axi_read(16#48#, d);
            if d /= bi then report "BEST_IDX " & to_hstring(d) & " exp " & to_hstring(bi) severity error; err := err + 1; end if;
            axi_read(16#4C#, d);
            if d /= bq then report "BEST_QSUM " & to_hstring(d) & " exp " & to_hstring(bq) severity error; err := err + 1; end if;
            axi_read(16#50#, d);
            if d /= bh then report "BEST_HITS " & to_hstring(d) & " exp " & to_hstring(bh) severity error; err := err + 1; end if;
            report "run " & integer'image(run) & ": best candidate " & integer'image(to_integer(unsigned(bi))) &
                   ", hits " & integer'image(to_integer(unsigned(bh))) & ", qsum " & integer'image(to_integer(unsigned(bq)));
        end loop;

        if err = 0 then
            report "SIMULATION PASSED";
        else
            report "SIMULATION FAILED (" & integer'image(err) & " errors)" severity failure;
        end if;
        std.env.finish;
    end process p_main;

end architecture sim;
