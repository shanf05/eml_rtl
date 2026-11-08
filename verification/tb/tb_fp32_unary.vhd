-- -----------------------------------------------------------------------------
-- tb_fp32_unary.vhd - bit-exact check of exp_fp32 / ln_fp32 against the C++ model
--
-- Vector file (from `fp32_model vectors`): one "<x hex> <y hex>" pair per line,
-- y = model result. The driver feeds x with random bubbles in i_valid; the
-- checker compares every o_valid result in order and checks the latency.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;
use ieee.math_real.all;

use std.textio.all;

use work.eml_pkg.all;

entity tb_fp32_unary is
    generic (
        G_FUNC       : string  := "exp";      -- "exp" | "ln"
        G_DOMAIN     : natural := 0;          -- ln: t_ln_domain'pos (0 IEEE, 1 ABS, 2 CLAMP)
        G_VECTORS    : string  := "vectors.txt";
        G_BUBBLE_PCT : natural := 25          -- % of cycles without i_valid
    );
end entity tb_fp32_unary;

architecture sim of tb_fp32_unary is

    function latency return positive is
    begin
        if G_FUNC = "ln" then
            return C_LN_FP32_LATENCY;
        end if;
        return C_EXP_FP32_LATENCY;
    end function latency;

    constant CLK_PERIOD : time     := 5 ns;
    constant LAT        : positive := latency;

    signal clk     : std_logic := '0';
    signal rst     : std_logic := '1';
    signal i_valid : std_logic := '0';
    signal i_x     : std_logic_vector(31 downto 0) := (others => '0');
    signal o_valid : std_logic;
    signal o_y     : std_logic_vector(31 downto 0);

    signal ref_valid : std_logic_vector(1 to LAT) := (others => '0');
    signal done_in   : boolean := false;
    signal n_in      : natural := 0;

begin

    clk <= not clk after CLK_PERIOD / 2;

    assert G_FUNC = "exp" or G_FUNC = "ln" report "tb: unknown G_FUNC " & G_FUNC severity failure;

    g_exp : if G_FUNC = "exp" generate
        dut : entity work.exp_fp32
            port map (clk => clk, rst => rst, i_valid => i_valid, i_x => i_x, o_valid => o_valid, o_y => o_y);
    end generate g_exp;

    g_ln : if G_FUNC = "ln" generate
        dut : entity work.ln_fp32
            generic map (G_DOMAIN => t_ln_domain'val(G_DOMAIN))
            port map (clk => clk, rst => rst, i_valid => i_valid, i_x => i_x, o_valid => o_valid, o_y => o_y);
    end generate g_ln;

    -- driver ---------------------------------------------------------------------
    p_drive : process
        file     f      : text;
        variable l      : line;
        variable x, y   : std_logic_vector(31 downto 0);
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
            hread(l, x);
            loop                                    -- random bubbles, garbage data
                uniform(s1, s2, r);
                exit when r * 100.0 >= real(G_BUBBLE_PCT);
                i_valid <= '0';
                uniform(s1, s2, r);
                i_x <= std_logic_vector(to_unsigned(integer(r * 65535.0), 16)) & x"DEAD";
                wait until rising_edge(clk);
            end loop;
            i_valid <= '1';
            i_x     <= x;
            n       := n + 1;
            wait until rising_edge(clk);
        end loop;
        i_valid <= '0';
        file_close(f);
        n_in    <= n;
        done_in <= true;
        wait;
    end process p_drive;

    -- expected o_valid timing ------------------------------------------------------
    p_ref_valid : process (clk)
    begin
        if rising_edge(clk) then
            ref_valid <= (i_valid and not rst) & ref_valid(1 to LAT - 1);
        end if;
    end process p_ref_valid;

    -- checker -----------------------------------------------------------------------
    p_check : process
        file     f       : text;
        variable l       : line;
        variable x, y    : std_logic_vector(31 downto 0);
        variable n_out   : natural := 0;
        variable n_err   : natural := 0;
        variable n_lat   : natural := 0;
        variable idle    : natural := 0;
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
                    hread(l, x);
                    hread(l, y);
                    n_out := n_out + 1;
                    if o_y /= y then
                        n_err := n_err + 1;
                        if n_err <= 20 then
                            report "MISMATCH x=" & to_hstring(x) & " got=" & to_hstring(o_y) &
                                   " exp=" & to_hstring(y) severity error;
                        end if;
                    end if;
                end if;
            elsif done_in then
                idle := idle + 1;
                exit when idle > 2 * LAT;
            end if;
        end loop;
        file_close(f);

        report G_FUNC & ": vectors in: " & integer'image(n_in) & ", results: " & integer'image(n_out) &
               ", mismatches: " & integer'image(n_err) & ", latency errors: " & integer'image(n_lat);
        if n_err = 0 and n_lat = 0 and n_out = n_in and n_in > 0 then
            report "SIMULATION PASSED";
        else
            report "SIMULATION FAILED" severity failure;
        end if;
        std.env.finish;
    end process p_check;

end architecture sim;
