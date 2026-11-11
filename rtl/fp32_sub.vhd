-- -----------------------------------------------------------------------------
-- fp32_sub.vhd - fully pipelined IEEE-754 binary32 subtraction y = a - b
--
--   * round to nearest even, gradual underflow (subnormal inputs / outputs)
--   * exact IEEE semantics, bit-identical to a - b on an IEEE FPU, except that
--     every NaN result is the canonical quiet NaN 0x7FC00000
--     (inf - inf -> NaN, x - x -> +0, (-0) - (+0) -> -0)
--   * fixed latency fp32_sub_latency(G_IN_REG) (8 with, 7 without input register),
--     no handshake; o_valid = delayed i_valid
--   * G_IN_REG = false drops the input register s1: only for inputs that come
--     directly from flip-flops (e.g. inside eml_node, where exp / ln outputs are
--     registered)
--   * rst only clears the valid chain, the datapath has no reset
--
-- Pipeline: a + (-b) on magnitudes with 3 extra bits (guard, round, sticky)
--   s1 input register
--   s2 classify, |a| >= |b| compare, both exponent differences (parallel)
--   s3 swap (X = larger magnitude), select + clamp exponent difference d
--   s4 align Y (shift right by d, sticky into the LSB), LZC limit marker
--   s5 X +- Y
--   s6 leading-zero count (limited by the marker -> subnormal results)
--   s7 normalize (1 right or lz left)
--   s8 round to nearest even, pack, special cases
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;

entity fp32_sub is
    generic (
        G_IN_REG : boolean := true      -- false: inputs must come directly from registers
    );
    port (
        clk     : in  std_logic;
        rst     : in  std_logic;                      -- sync, active high (valid chain only)
        i_valid : in  std_logic;
        i_a     : in  std_logic_vector(31 downto 0);
        i_b     : in  std_logic_vector(31 downto 0);
        o_valid : out std_logic;
        o_y     : out std_logic_vector(31 downto 0)
    );
end entity fp32_sub;

architecture rtl of fp32_sub is

    constant W : natural := 27;                       -- hidden + 23 fraction + guard/round/sticky

    constant SP_NONE : std_logic_vector(1 downto 0) := "00";
    constant SP_INF  : std_logic_vector(1 downto 0) := "10";
    constant SP_NAN  : std_logic_vector(1 downto 0) := "11";

    constant FP_QNAN : std_logic_vector(31 downto 0) := x"7FC00000";

    -- leading-zero count of a W-bit vector (all zero -> W-1, never used: zero flag)
    function lzc(v : unsigned(W - 1 downto 0)) return natural is
    begin
        for i in W - 1 downto 0 loop
            if v(i) = '1' then
                return W - 1 - i;
            end if;
        end loop;
        return W - 1;
    end function lzc;

    constant LAT    : positive := fp32_sub_latency(G_IN_REG);
    signal valid_sr : std_logic_vector(1 to LAT) := (others => '0');

    signal s1_a, s1_b : std_logic_vector(31 downto 0);

    -- s2
    signal s2_age   : boolean;                        -- |a| >= |b|
    signal s2_sa    : std_logic;
    signal s2_sb    : std_logic;                      -- sign of -b
    signal s2_ea1   : unsigned(7 downto 0);           -- effective exponents (>= 1)
    signal s2_eb1   : unsigned(7 downto 0);
    signal s2_ma    : unsigned(23 downto 0);          -- with hidden bit
    signal s2_mb    : unsigned(23 downto 0);
    signal s2_dab   : unsigned(7 downto 0);
    signal s2_dba   : unsigned(7 downto 0);
    signal s2_spec  : std_logic_vector(1 downto 0);

    -- s3
    signal s3_ex    : unsigned(7 downto 0);           -- effective exponent of X (>= 1)
    signal s3_mx    : unsigned(23 downto 0);
    signal s3_my    : unsigned(23 downto 0);
    signal s3_d     : natural range 0 to W;
    signal s3_sub   : std_logic;                      -- effective subtraction
    signal s3_sx    : std_logic;
    signal s3_zs    : std_logic;                      -- sign of an exact zero result
    signal s3_spec  : std_logic_vector(1 downto 0);

    -- s4
    signal s4_x     : unsigned(W - 1 downto 0);
    signal s4_y     : unsigned(W - 1 downto 0);
    signal s4_mark  : unsigned(W - 1 downto 0);       -- one-hot LZC limit (exponent 1)
    signal s4_ex    : unsigned(7 downto 0);
    signal s4_sub, s4_sx, s4_zs : std_logic;
    signal s4_spec  : std_logic_vector(1 downto 0);

    -- s5
    signal s5_r     : unsigned(W downto 0);
    signal s5_mark  : unsigned(W - 1 downto 0);
    signal s5_ex    : unsigned(7 downto 0);
    signal s5_sx, s5_zs : std_logic;
    signal s5_spec  : std_logic_vector(1 downto 0);

    -- s6
    signal s6_r     : unsigned(W downto 0);
    signal s6_lz    : natural range 0 to W - 1;
    signal s6_zero  : std_logic;
    signal s6_ex    : unsigned(7 downto 0);
    signal s6_sx, s6_zs : std_logic;
    signal s6_spec  : std_logic_vector(1 downto 0);

    -- s7
    signal s7_n     : unsigned(W - 1 downto 0);
    signal s7_base  : unsigned(7 downto 0);           -- exponent field - 1 (0 for subnormal)
    signal s7_ovf   : std_logic;
    signal s7_zero  : std_logic;
    signal s7_sx, s7_zs : std_logic;
    signal s7_spec  : std_logic_vector(1 downto 0);

    signal s8_y     : std_logic_vector(31 downto 0);

begin

    p_valid : process (clk)
    begin
        if rising_edge(clk) then
            if rst = '1' then
                valid_sr <= (others => '0');
            else
                valid_sr <= i_valid & valid_sr(1 to LAT - 1);
            end if;
        end if;
    end process p_valid;

    o_valid <= valid_sr(LAT);

    -- s1: input register (or wires when the inputs are already registered)
    gen_in_reg : if G_IN_REG generate
        p_in : process (clk)
        begin
            if rising_edge(clk) then
                s1_a <= i_a;
                s1_b <= i_b;
            end if;
        end process p_in;
    else generate
        s1_a <= i_a;
        s1_b <= i_b;
    end generate gen_in_reg;

    p_pipe : process (clk)
        variable sa, sb       : std_logic;
        variable ea, eb       : unsigned(7 downto 0);
        variable ma, mb       : unsigned(22 downto 0);
        variable ea1, eb1     : unsigned(7 downto 0);
        variable ha, hb       : std_logic;                   -- hidden bits
        variable nan_a, nan_b : boolean;
        variable inf_a, inf_b : boolean;
                variable yext, mask   : unsigned(W - 1 downto 0);
        variable sh           : unsigned(W - 1 downto 0);
        variable n            : unsigned(W - 1 downto 0);
        variable q            : unsigned(23 downto 0);
        variable up           : unsigned(0 downto 0);
        variable y            : unsigned(30 downto 0);
    begin
        if rising_edge(clk) then
            -- s2: a - b = a + (-b); compare magnitudes, both exponent differences ------
            sa    := s1_a(31);
            sb    := not s1_b(31);
            ea    := unsigned(s1_a(30 downto 23));
            eb    := unsigned(s1_b(30 downto 23));
            ma    := unsigned(s1_a(22 downto 0));
            mb    := unsigned(s1_b(22 downto 0));
            nan_a := ea = 255 and ma /= 0;
            nan_b := eb = 255 and mb /= 0;
            inf_a := ea = 255 and ma = 0;
            inf_b := eb = 255 and mb = 0;
            ha    := '1' when ea /= 0 else '0';
            hb    := '1' when eb /= 0 else '0';
            ea1   := ea when ea /= 0 else to_unsigned(1, 8);
            eb1   := eb when eb /= 0 else to_unsigned(1, 8);

            s2_age <= unsigned(s1_a(30 downto 0)) >= unsigned(s1_b(30 downto 0));
            s2_sa  <= sa;
            s2_sb  <= sb;
            s2_ea1 <= ea1;
            s2_eb1 <= eb1;
            s2_ma  <= ha & ma;
            s2_mb  <= hb & mb;
            s2_dab <= ea1 - eb1;
            s2_dba <= eb1 - ea1;
            if nan_a or nan_b or (inf_a and inf_b and sa /= sb) then
                s2_spec <= SP_NAN;
            elsif inf_a or inf_b then
                s2_spec <= SP_INF;                     -- X is the infinite operand
            else
                s2_spec <= SP_NONE;
            end if;

            -- s3: swap, X = operand with the larger magnitude ---------------------------
            if s2_age then
                s3_ex <= s2_ea1;
                s3_mx <= s2_ma;
                s3_my <= s2_mb;
                s3_d  <= minimum(to_integer(s2_dab), W);
                s3_sx <= s2_sa;
            else
                s3_ex <= s2_eb1;
                s3_mx <= s2_mb;
                s3_my <= s2_ma;
                s3_d  <= minimum(to_integer(s2_dba), W);
                s3_sx <= s2_sb;
            end if;
            s3_sub  <= s2_sa xor s2_sb;
            s3_zs   <= s2_sa and s2_sb;                -- RNE: x - x = +0, (-0) + (-0) = -0
            s3_spec <= s2_spec;

            -- s4: align, sticky into the LSB ------------------------------------------
            yext := s3_my & "000";
            for i in mask'range loop
                mask(i) := '1' when i < s3_d else '0';
            end loop;
            sh      := shift_right(yext, s3_d);
            sh(0)   := sh(0) or (or (yext and mask));
            s4_y    <= sh;
            s4_x    <= s3_mx & "000";
            s4_mark <= (others => '0');
            if to_integer(s3_ex) >= 1 and to_integer(s3_ex) <= W then
                s4_mark(W - to_integer(s3_ex)) <= '1';  -- lz <= ex - 1
            end if;
            s4_ex   <= s3_ex;
            s4_sub  <= s3_sub;
            s4_sx   <= s3_sx;
            s4_zs   <= s3_zs;
            s4_spec <= s3_spec;

            -- s5: magnitude add / subtract (X >= Y) ----------------------------------
            if s4_sub = '1' then
                s5_r <= resize(s4_x, W + 1) - resize(s4_y, W + 1);
            else
                s5_r <= resize(s4_x, W + 1) + resize(s4_y, W + 1);
            end if;
            s5_mark <= s4_mark;
            s5_ex   <= s4_ex;
            s5_sx   <= s4_sx;
            s5_zs   <= s4_zs;
            s5_spec <= s4_spec;

            -- s6: leading zeros (limited to ex - 1) ------------------------------------
            s6_r    <= s5_r;
            s6_lz   <= lzc(s5_r(W - 1 downto 0) or s5_mark);
            s6_zero <= '1' when s5_r = 0 else '0';
            s6_ex   <= s5_ex;
            s6_sx   <= s5_sx;
            s6_zs   <= s5_zs;
            s6_spec <= s5_spec;

            -- s7: normalize ----------------------------------------------------------------
            if s6_r(W) = '1' then                      -- carry: shift right by one, keep sticky
                n       := s6_r(W downto 1);
                n(0)    := s6_r(1) or s6_r(0);
                s7_base <= s6_ex;                      -- (ex + 1) - 1
                s7_ovf  <= '1' when s6_ex = 254 else '0';
            else
                n       := shift_left(s6_r(W - 1 downto 0), s6_lz);
                s7_base <= s6_ex - s6_lz - 1 when n(W - 1) = '1' else (others => '0');
                s7_ovf  <= '0';
            end if;
            s7_n    <= n;
            s7_zero <= s6_zero;
            s7_sx   <= s6_sx;
            s7_zs   <= s6_zs;
            s7_spec <= s6_spec;

            -- s8: round to nearest even, pack -------------------------------------------
            -- (base << 23) + q: q holds the hidden bit, so a rounding carry ripples
            -- into the exponent (next binade, min normal or +inf)
            q     := s7_n(W - 1 downto 3);
            up(0) := s7_n(2) and (s7_n(1) or s7_n(0) or q(0));
            y     := shift_left(resize(s7_base, 31), 23) + resize(q, 31) + up;
            if s7_spec = SP_NAN then
                s8_y <= FP_QNAN;
            elsif s7_spec = SP_INF or s7_ovf = '1' then
                s8_y <= s7_sx & "1111111100000000000000000000000";
            elsif s7_zero = '1' then
                s8_y <= s7_zs & "0000000000000000000000000000000";
            else
                s8_y <= s7_sx & std_logic_vector(y);
            end if;
        end if;
    end process p_pipe;

    o_y <= s8_y;

end architecture rtl;
