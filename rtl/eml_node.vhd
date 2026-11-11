-- -----------------------------------------------------------------------------
-- eml_node.vhd - one EML operator node: z = eml(x, y) = exp(x) - ln(y), FP32
--
--   exp_fp32(x) ----[delay]----\
--                               fp32_sub ---> z
--   ln_fp32(y)  ----[delay]----/
--
--   * the faster branch is delayed to the slower one (latencies from eml_pkg)
--   * extended-real semantics of the IEEE default: ln(0) = -inf -> z = +inf,
--     exp(-inf) = 0, ln(y < 0) = NaN, exp(+inf) - ln(+inf) = inf - inf = NaN
--   * fixed latency C_EML_LATENCY, no handshake; o_valid = delayed i_valid
--   * bit-exact to fp32bin::EmlModel in verification/src/fp32_binary_models.hpp
--
-- Phase mode (G_PHASE = true): every value carries a phase bit p, value =
-- v + i*pi*p. This is exact complex (principal branch) EML for trees with real
-- leaves, as long as no flagged value is fed into an ln input:
--   exp(x + i*pi*xp) = (-1)^xp e^x       (sign flip of the exp result)
--   ln(y)            = ln|y| + i*pi*[y<0] (ln in ABS domain, zp = [y < 0])
--   yp = 1           -> ln of a complex value: not representable -> z = NaN
-- G_DOMAIN is ignored in phase mode (ABS is required). o_zp is only meaningful
-- for non-NaN z.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

use work.eml_pkg.all;
use work.exp_fp32_pkg.all;

entity eml_node is
    generic (
        G_DOMAIN     : t_ln_domain := LN_DOMAIN_IEEE;   -- ln handling of y <= 0 (not in phase mode)
        G_SUBNORMALS : boolean     := C_SUBNORMALS;     -- exp: false = flush subnormal results
        G_PHASE      : boolean     := false             -- phase-bit (+- i*pi) extension
    );
    port (
        clk     : in  std_logic;
        rst     : in  std_logic;                        -- sync, active high (valid chains only)
        i_valid : in  std_logic;
        i_x     : in  std_logic_vector(31 downto 0);
        i_y     : in  std_logic_vector(31 downto 0);
        i_xp    : in  std_logic := '0';                 -- phase of x (G_PHASE)
        i_yp    : in  std_logic := '0';                 -- phase of y (G_PHASE)
        o_valid : out std_logic;
        o_z     : out std_logic_vector(31 downto 0);
        o_zp    : out std_logic                         -- phase of z (G_PHASE, else '0')
    );
end entity eml_node;

architecture rtl of eml_node is

    constant EXP_DELAY : natural := C_EML_BRANCH_LATENCY - C_EXP_FP32_LATENCY;
    constant LN_DELAY  : natural := C_EML_BRANCH_LATENCY - C_LN_FP32_LATENCY;

    function ln_domain return t_ln_domain is
    begin
        if G_PHASE then
            return LN_DOMAIN_ABS;
        end if;
        return G_DOMAIN;
    end function ln_domain;

    signal exp_valid, ln_valid : std_logic;
    signal exp_y, ln_y         : std_logic_vector(31 downto 0);
    signal exp_s, exp_d, ln_d  : std_logic_vector(31 downto 0);
    signal ln_in               : std_logic_vector(31 downto 0);
    signal sub_valid           : std_logic;

begin

    u_exp : entity work.exp_fp32
        generic map (G_SUBNORMALS => G_SUBNORMALS)
        port map (clk => clk, rst => rst, i_valid => i_valid, i_x => i_x, o_valid => exp_valid, o_y => exp_y);

    u_ln : entity work.ln_fp32
        generic map (G_DOMAIN => ln_domain)
        port map (clk => clk, rst => rst, i_valid => i_valid, i_x => ln_in, o_valid => ln_valid, o_y => ln_y);

    -- ------------------------------------------------------------------------
    -- phase handling
    -- ------------------------------------------------------------------------
    gen_nophase : if not G_PHASE generate
        ln_in <= i_y;
        exp_s <= exp_y;
        o_zp  <= '0';
    end generate gen_nophase;

    gen_phase : if G_PHASE generate
        signal xp_d, zp_in, zp_d : std_logic_vector(0 downto 0);
        signal y_neg             : std_logic;
    begin
        -- ln of a flagged value is not representable -> NaN through the ln branch
        ln_in <= x"7FC00000" when i_yp = '1' else i_y;

        -- exp(x + i*pi) = -e^x: flip the sign of the exp result
        u_xp_delay : entity work.delay_line
            generic map (G_WIDTH => 1, G_DEPTH => C_EXP_FP32_LATENCY)
            port map (clk => clk, d(0) => i_xp, q => xp_d);
        exp_s <= (exp_y(31) xor xp_d(0)) & exp_y(30 downto 0);

        -- zp = [y < 0] (strictly negative, not NaN), unless y itself was flagged
        y_neg    <= '1' when i_y(31) = '1' and i_y(30 downto 0) /= "000" & x"0000000" and
                             not (i_y(30 downto 23) = x"FF" and i_y(22 downto 0) /= "000" & x"00000") else '0';
        zp_in(0) <= y_neg and not i_yp;
        u_zp_delay : entity work.delay_line
            generic map (G_WIDTH => 1, G_DEPTH => C_EML_LATENCY)
            port map (clk => clk, d => zp_in, q => zp_d);
        o_zp <= zp_d(0);
    end generate gen_phase;

    -- ------------------------------------------------------------------------
    -- branch alignment + subtraction
    -- ------------------------------------------------------------------------
    u_exp_delay : entity work.delay_line
        generic map (G_WIDTH => 32, G_DEPTH => EXP_DELAY)
        port map (clk => clk, d => exp_s, q => exp_d);

    u_ln_delay : entity work.delay_line
        generic map (G_WIDTH => 32, G_DEPTH => LN_DELAY)
        port map (clk => clk, d => ln_y, q => ln_d);

    -- valid of the slower branch (its delay is 0, so it comes straight out of a reset chain)
    sub_valid <= ln_valid when LN_DELAY = 0 else exp_valid;

    -- exp_d / ln_d come straight from flip-flops (exp / ln output registers, exp via a
    -- 2-deep delay) -> the subtractor's input register would only add a cycle
    u_sub : entity work.fp32_sub
        generic map (G_IN_REG => false)
        port map (clk => clk, rst => rst, i_valid => sub_valid, i_a => exp_d, i_b => ln_d,
                  o_valid => o_valid, o_y => o_z);

end architecture rtl;
