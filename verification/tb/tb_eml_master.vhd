-- -----------------------------------------------------------------------------
-- tb_eml_master.vhd - bit-exact check of eml_master against `fp32_model master`
--
-- Vector line: "<cfg hex> <v1 hex> .. <vNV hex> <z hex> <zp hex>"; the config
-- changes with every vector (a different tree per clock cycle). Random bubbles
-- in i_valid, every o_valid result compared in order, latency checked.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;

use std.textio.all;

use work.eml_pkg.all;

entity tb_eml_master is
    generic (
        G_DEPTH      : positive := 4;
        G_NUM_VARS   : positive := 2;
        G_PHASE      : boolean  := true;
        G_DOMAIN     : natural  := 0;
        G_VECTORS    : string   := "vectors.txt";
        G_BUBBLE_PCT : natural  := 25
    );
end entity tb_eml_master;

architecture sim of tb_eml_master is

    constant CLK_PERIOD : time     := 5 ns;
    constant LAT        : positive := eml_master_latency(G_DEPTH);
    constant CFGW       : positive := eml_cfg_width(G_DEPTH, G_NUM_VARS);
    constant CFGW4      : positive := ((CFGW + 3) / 4) * 4;          -- hex digits in the file

    signal clk     : std_logic := '0';
    signal rst     : std_logic := '1';
    signal i_valid : std_logic := '0';
    signal i_vars  : std_logic_vector(32 * G_NUM_VARS - 1 downto 0) := (others => '0');
    signal i_cfg   : std_logic_vector(CFGW - 1 downto 0) := (others => '0');
    signal o_valid : std_logic;
    signal o_z     : std_logic_vector(31 downto 0);
    signal o_zp    : std_logic;

    signal ref_valid : std_logic_vector(1 to LAT) := (others => '0');
    signal done_in   : boolean := false;
    signal n_in      : natural := 0;

begin

    clk <= not clk after CLK_PERIOD / 2;

    dut : entity work.eml_master
        generic map (G_DEPTH => G_DEPTH, G_NUM_VARS => G_NUM_VARS, G_PHASE => G_PHASE,
                     G_DOMAIN => t_ln_domain'val(G_DOMAIN))
        port map (clk => clk, rst => rst, i_valid => i_valid, i_vars => i_vars, i_cfg => i_cfg,
                  o_valid => o_valid, o_z => o_z, o_zp => o_zp);

    -- driver ---------------------------------------------------------------------
    p_drive : process
        file     f      : text;
        variable l      : line;
        variable cfg    : std_logic_vector(CFGW4 - 1 downto 0);
        variable v      : std_logic_vector(31 downto 0);
        variable vars   : std_logic_vector(32 * G_NUM_VARS - 1 downto 0);
        variable s1, s2 : positive := 7;
        variable r      : real;
        variable n      : natural := 0;
    begin
        file_open(f, G_VECTORS, read_mode);
        wait for 4 * CLK_PERIOD;
        wait until rising_edge(clk);
        rst <= '0';
        while not endfile(f) loop
            readline(f, l);
            hread(l, cfg);
            for k in 0 to G_NUM_VARS - 1 loop
                hread(l, v);
                vars(32 * k + 31 downto 32 * k) := v;
            end loop;
            loop                                    -- random bubbles, garbage data + config
                uniform(s1, s2, r);
                exit when r * 100.0 >= real(G_BUBBLE_PCT);
                i_valid <= '0';
                i_vars  <= not vars;
                i_cfg   <= not cfg(CFGW - 1 downto 0);
                wait until rising_edge(clk);
            end loop;
            i_valid <= '1';
            i_vars  <= vars;
            i_cfg   <= cfg(CFGW - 1 downto 0);
            n       := n + 1;
            wait until rising_edge(clk);
        end loop;
        i_valid <= '0';
        file_close(f);
        n_in    <= n;
        done_in <= true;
        wait;
    end process p_drive;

    p_ref_valid : process (clk)
    begin
        if rising_edge(clk) then
            ref_valid <= (i_valid and not rst) & ref_valid(1 to LAT - 1);
        end if;
    end process p_ref_valid;

    -- checker -----------------------------------------------------------------------
    p_check : process
        file     f     : text;
        variable l     : line;
        variable cfg   : std_logic_vector(CFGW4 - 1 downto 0);
        variable v, z  : std_logic_vector(31 downto 0);
        variable zp    : std_logic_vector(3 downto 0);
        variable n_out : natural := 0;
        variable n_err : natural := 0;
        variable n_lat : natural := 0;
        variable idle  : natural := 0;
    begin
        file_open(f, G_VECTORS, read_mode);
        loop
            wait until rising_edge(clk);
            if o_valid /= ref_valid(LAT) then
                n_lat := n_lat + 1;
            end if;
            if o_valid = '1' then
                idle := 0;
                if endfile(f) then
                    report "more outputs than vectors" severity error;
                    n_err := n_err + 1;
                else
                    readline(f, l);
                    hread(l, cfg);
                    for k in 0 to G_NUM_VARS - 1 loop
                        hread(l, v);
                    end loop;
                    hread(l, z);
                    hread(l, zp);
                    n_out := n_out + 1;
                    if o_z /= z or (G_PHASE and o_zp /= zp(0)) then
                        n_err := n_err + 1;
                        if n_err <= 20 then
                            report "MISMATCH cfg=" & to_hstring(cfg) & " got=" & to_hstring(o_z) & "/" &
                                   std_logic'image(o_zp) & " exp=" & to_hstring(z) & "/" & to_hstring(zp)
                                severity error;
                        end if;
                    end if;
                end if;
            elsif done_in then
                idle := idle + 1;
                exit when idle > 2 * LAT;
            end if;
        end loop;
        file_close(f);

        report "eml_master (depth " & integer'image(G_DEPTH) & "): vectors in: " & integer'image(n_in) &
               ", results: " & integer'image(n_out) & ", mismatches: " & integer'image(n_err) &
               ", latency errors: " & integer'image(n_lat);
        if n_err = 0 and n_lat = 0 and n_out = n_in and n_in > 0 then
            report "SIMULATION PASSED";
        else
            report "SIMULATION FAILED" severity failure;
        end if;
        std.env.finish;
    end process p_check;

end architecture sim;
