-- -----------------------------------------------------------------------------
-- exp_fp32.vhd - fully pipelined FP32 e^x, 1 result / clock
--
-- Bit-exact implementation of verification/src/exp_fp32_model.cpp (all widths,
-- constants and ROMs come from the generated exp_fp32_pkg).
--   * faithful rounding (< 1 ulp) for all 2^32 inputs, ~99.98 % correctly rounded
--   * subnormal results (G_SUBNORMALS) / FTZ, NaN -> 0x7FC00000, overflow -> +inf
--   * fixed latency C_EXP_FP32_LATENCY, no handshake; o_valid = delayed i_valid
--   * rst only clears the valid chain, the datapath has no reset
--
-- Pipeline (sN = register stage N, see the model for the arithmetic):
--   s1      input register
--   s2-s4   unpack / special cases, mantissa -> fixed point X
--   s5-s7   k = round(X / ln2)                        (1 DSP)
--   s8-s10  R = X - k*ln2, k*ln2 from two LUT ROMs    (no DSP)
--   s8-s9   exponent / overflow / denormalization info for both
--           normalization cases, precomputed from k (off the critical path)
--   s11-s13 T = e^A (BRAM18), Z^2 (1 DSP), Z^3/6 (LUT ROM)
--   s14     P = Z + Z^2/2 + Z^3/6
--   s15-s19 E = T + T*P                               (2 DSP)
--   s20     normalize E to [1, 2) (select precomputed exponent info)
--   s21     denormalize shift + sticky
--   s22     round to nearest even, pack, special-case mux
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;
use work.exp_fp32_pkg.all;

entity exp_fp32 is
    generic (
        G_SUBNORMALS : boolean := C_SUBNORMALS   -- false: flush subnormal results to +0
    );
    port (
        clk     : in  std_logic;
        rst     : in  std_logic;                      -- sync, active high (valid chain only)
        i_valid : in  std_logic;
        i_x     : in  std_logic_vector(31 downto 0);
        o_valid : out std_logic;
        o_y     : out std_logic_vector(31 downto 0)
    );
end entity exp_fp32;

architecture rtl of exp_fp32 is

    -- ------------------------------------------------------------------------
    -- derived widths
    -- ------------------------------------------------------------------------
    constant MAGW  : natural := C_WIX + C_WFX;                 -- |X|
    constant XW    : natural := MAGW + 1;                      -- X (signed)
    constant XHW   : natural := 1 + C_WIX + C_K_XFRAC;         -- X MSBs for k
    constant KSH   : natural := C_K_XFRAC + C_K_CFRAC;
    constant KPW   : natural := XHW + C_INV_LN2_W + 1;         -- k product (signed)
    constant KW    : natural := KPW - KSH;                     -- k (signed)
    constant KLO   : natural := 5;                             -- k = k_hi * 2^KLO + k_lo
    constant KHI   : natural := KW - KLO;
    constant RFW   : natural := C_WF_LN2 + 1;                  -- R before truncation (mod 2^RFW)
    constant RW    : natural := C_WF_R + 1;                    -- R (signed)
    constant ZW    : natural := C_WF_R - C_A_BITS;             -- Z (unsigned)
    constant TW    : natural := C_WF_T + 1;                    -- T = e^A
    constant SQW   : natural := 2 * C_ZSQ_BITS;
    constant SQSH  : natural := 2 * (C_A_BITS + C_ZSQ_BITS) + 1 - C_WF_R;
    constant PW    : natural := ZW + 1;                        -- P (unsigned)
    constant TMW   : natural := C_T_MUL_FRAC + 1;              -- T at the multiplier
    constant PMW   : natural := C_P_MUL_FRAC - C_A_BITS + 1;   -- P at the multiplier
    constant TPW   : natural := TMW + PMW;
    constant TPSH  : natural := C_T_MUL_FRAC + C_P_MUL_FRAC - C_WF_E;
    constant EW    : natural := C_WF_E + 1;                    -- E = e^R
    constant RNDSH : natural := C_WF_E - 23;                   -- LSBs dropped by rounding
    constant DMAX  : natural := C_WF_E + 1 - RNDSH;            -- larger denorm shift -> +0

    -- special-case codes
    constant SP_NONE : std_logic_vector(1 downto 0) := "00";
    constant SP_ZERO : std_logic_vector(1 downto 0) := "01";
    constant SP_INF  : std_logic_vector(1 downto 0) := "10";
    constant SP_NAN  : std_logic_vector(1 downto 0) := "11";

    constant FP_QNAN : std_logic_vector(31 downto 0) := x"7FC00000";
    constant FP_PINF : std_logic_vector(31 downto 0) := x"7F800000";

    -- ------------------------------------------------------------------------
    -- k*ln2 = k_hi*2^KLO*ln2 + k_lo*ln2 (mod 2^RFW): exact, two 2^5-entry ROMs
    -- ------------------------------------------------------------------------
    type t_kl_rom is array (0 to 2 ** KLO - 1) of signed(RFW - 1 downto 0);

    function kl_rom(hi : boolean) return t_kl_rom is
        variable rom  : t_kl_rom;
        variable kv   : integer;
        variable prod : signed(16 + C_WF_LN2 downto 0);
    begin
        for i in rom'range loop
            if hi then   -- index = two's complement k_hi (KHI bits), weight 2^KLO
                kv := (i - (2 ** KHI) * boolean'pos(i >= 2 ** (KHI - 1))) * 2 ** KLO;
            else
                kv := i;
            end if;
            prod   := to_signed(kv, 16) * signed('0' & C_LN2);
            rom(i) := prod(RFW - 1 downto 0);
        end loop;
        return rom;
    end function kl_rom;

    constant KL_HI_ROM : t_kl_rom := kl_rom(true);
    constant KL_LO_ROM : t_kl_rom := kl_rom(false);

    -- ------------------------------------------------------------------------
    -- exponent info for one normalization case, be = k + off (off = 127 / 126)
    --   [14] ovf  [13] zero  [12:8] denorm shift d  [7:0] exponent field base
    -- all fields are independent compares / adds of k against constants
    -- (parallel, short carry chains)
    -- ------------------------------------------------------------------------
    subtype t_einfo is std_logic_vector(14 downto 0);

    function exp_info(k : signed(KW - 1 downto 0); off : integer; subn : boolean) return t_einfo is
        variable info : t_einfo := (others => '0');
        variable base : signed(KW downto 0);
        variable d    : signed(KW downto 0);
    begin
        base := resize(k, KW + 1) + (off - 1);              -- be - 1
        d    := to_signed(1 - off, KW + 1) - k;             -- 1 - be
        if k >= 255 - off then                              -- be >= 255
            info(14) := '1';
        end if;
        if k >= 1 - off then                                -- be >= 1: normal
            info(7 downto 0) := std_logic_vector(base(7 downto 0));
        elsif k < 1 - off - DMAX or not subn then           -- d > DMAX: underflow
            info(13) := '1';
        else
            info(12 downto 8) := std_logic_vector(d(4 downto 0));
        end if;
        return info;
    end function exp_info;

    attribute use_dsp   : string;
    attribute rom_style : string;

    -- ------------------------------------------------------------------------
    -- pipeline registers
    -- ------------------------------------------------------------------------
    signal valid_sr : std_logic_vector(1 to C_EXP_FP32_LATENCY) := (others => '0');

    signal s1_x    : std_logic_vector(31 downto 0);

    signal s2_sign : std_logic;
    signal s2_m    : unsigned(23 downto 0);
    signal s2_rsh  : natural range 0 to MAGW;
    signal s2_spec : std_logic_vector(1 downto 0);

    signal s3_sign : std_logic;
    signal s3_mag  : unsigned(MAGW - 1 downto 0);

    signal s4_x    : signed(XW - 1 downto 0);

    signal s5_xh   : signed(XHW - 1 downto 0);
    signal s6_kmul : signed(KPW - 1 downto 0);
    signal s7_kp   : signed(KPW - 1 downto 0);
    signal s7_k    : signed(KW - 1 downto 0);
    attribute use_dsp of s6_kmul : signal is "yes";

    signal s8_klh  : signed(RFW - 1 downto 0);
    signal s8_kll  : signed(RFW - 1 downto 0);
    attribute rom_style of s8_klh : signal is "distributed";
    attribute rom_style of s8_kll : signal is "distributed";
    signal s9_kl   : signed(RFW - 1 downto 0);
    signal s9_x    : signed(XW - 1 downto 0);
    signal s10_r   : signed(RW - 1 downto 0);

    signal s8_k    : signed(KW - 1 downto 0);      -- fabric copy of k (DSP output)
    signal s9_info : std_logic_vector(2 * t_einfo'length - 1 downto 0);
    signal s19_info: std_logic_vector(2 * t_einfo'length - 1 downto 0);

    signal s11_t   : std_logic_vector(TW - 1 downto 0);
    signal s12_t   : std_logic_vector(TW - 1 downto 0);
    attribute rom_style of s11_t : signal is "block";

    signal s11_zs  : unsigned(C_ZSQ_BITS - 1 downto 0);
    signal s12_sq  : unsigned(SQW - 1 downto 0);
    signal s13_sq  : unsigned(SQW - 1 downto 0);
    attribute use_dsp of s12_sq : signal is "yes";

    signal s11_h3  : unsigned(C_CUBE_W - 1 downto 0);
    signal s12_h3  : unsigned(C_CUBE_W - 1 downto 0);
    signal s13_h3  : unsigned(C_CUBE_W - 1 downto 0);

    signal s13_z   : unsigned(ZW - 1 downto 0);
    signal s14_p   : unsigned(PW - 1 downto 0);
    signal s14_t   : unsigned(TW - 1 downto 0);

    signal s15_tm  : unsigned(TMW - 1 downto 0);
    signal s15_pm  : unsigned(PMW - 1 downto 0);
    signal s16_tp  : unsigned(TPW - 1 downto 0);
    signal s17_tp  : unsigned(TPW - 1 downto 0);
    signal s18_tp  : unsigned(TPW - 1 downto 0);
    signal s18_t   : unsigned(TW - 1 downto 0);
    attribute use_dsp of s16_tp : signal is "yes";

    signal s19_e   : unsigned(EW - 1 downto 0);

    signal s20_n    : unsigned(EW - 1 downto 0);
    signal s20_info : t_einfo;

    signal s21_s    : unsigned(EW - 1 downto RNDSH - 1);   -- q & guard
    signal s21_rest : std_logic;                           -- OR of all bits below guard
    signal s21_info : t_einfo;
    signal s21_spec : std_logic_vector(1 downto 0);

    signal s22_y    : std_logic_vector(31 downto 0);

    -- delay line taps (slv)
    signal x_d_in, x_d_out : std_logic_vector(XW - 1 downto 0);
    signal z_d_in, z_d_out : std_logic_vector(ZW - 1 downto 0);
    signal t_d1_out        : std_logic_vector(TW - 1 downto 0);
    signal t_d2_out        : std_logic_vector(TW - 1 downto 0);
    signal sp_d_out        : std_logic_vector(1 downto 0);

begin

    assert C_WF_E = C_WF_T report "exp_fp32: RTL assumes C_WF_E = C_WF_T" severity failure;
    assert PMW <= 24 and TMW <= 34 report "exp_fp32: T*P exceeds the 2-DSP48E1 layout" severity failure;
    assert 2 * (C_A_BITS + C_ZSQ_BITS) + 1 >= C_WF_R report "exp_fp32: SQSH < 0" severity failure;
    assert DMAX < 32 report "exp_fp32: denorm shift exceeds 5 bits" severity failure;

    -- ------------------------------------------------------------------------
    -- valid chain (the only reset in the design)
    -- ------------------------------------------------------------------------
    p_valid : process (clk)
    begin
        if rising_edge(clk) then
            if rst = '1' then
                valid_sr <= (others => '0');
            else
                valid_sr <= i_valid & valid_sr(1 to C_EXP_FP32_LATENCY - 1);
            end if;
        end if;
    end process p_valid;

    o_valid <= valid_sr(C_EXP_FP32_LATENCY);

    -- ------------------------------------------------------------------------
    -- s1-s4: unpack, special cases, X = (-1)^s * M * 2^(e-150)
    -- ------------------------------------------------------------------------
    p_unpack : process (clk)
        variable e  : natural range 0 to 255;
        variable e1 : natural range 1 to 255;
    begin
        if rising_edge(clk) then
            -- s1
            s1_x <= i_x;

            -- s2
            e  := to_integer(unsigned(s1_x(30 downto 23)));
            e1 := maximum(e, 1);
            s2_sign <= s1_x(31);
            s2_m    <= unsigned('1' & s1_x(22 downto 0)) when e /= 0 else unsigned('0' & s1_x(22 downto 0));
            if e1 >= 126 + C_WIX then
                s2_rsh <= 0;                                   -- largest X (or special)
            else
                s2_rsh <= minimum(126 + C_WIX - e1, MAGW);     -- MAGW: shifted out -> 0
            end if;
            if e = 255 and unsigned(s1_x(22 downto 0)) /= 0 then
                s2_spec <= SP_NAN;
            elsif e >= 127 + C_WIX then                        -- |x| >= 2^C_WIX or inf
                s2_spec <= SP_ZERO when s1_x(31) = '1' else SP_INF;
            else
                s2_spec <= SP_NONE;
            end if;

            -- s3: magnitude, truncated toward zero
            s3_sign <= s2_sign;
            s3_mag  <= shift_right(shift_left(resize(s2_m, MAGW), MAGW - 24), s2_rsh);

            -- s4
            s4_x <= -signed('0' & s3_mag) when s3_sign = '1' else signed('0' & s3_mag);
        end if;
    end process p_unpack;

    -- ------------------------------------------------------------------------
    -- s5-s7: k = (floor(X * 2^-(wfx-k_xfrac)) * INV_LN2 + 2^(KSH-1)) >> KSH
    -- ------------------------------------------------------------------------
    p_k : process (clk)
    begin
        if rising_edge(clk) then
            s5_xh   <= s4_x(XW - 1 downto XW - XHW);
            s6_kmul <= s5_xh * to_signed(C_INV_LN2, C_INV_LN2_W + 1);
            s7_kp   <= s6_kmul + to_signed(2 ** (KSH - 1), KPW);
        end if;
    end process p_k;

    s7_k <= s7_kp(KPW - 1 downto KSH);

    -- ------------------------------------------------------------------------
    -- s8-s10: R = (X << (wf_ln2-wfx)) - k*LN2, computed mod 2^RFW (R is known to
    -- lie in [-1/2, 1/2)), then truncated to C_WF_R fraction bits
    -- ------------------------------------------------------------------------
    p_r : process (clk)
        variable rf : signed(RFW - 1 downto 0);
    begin
        if rising_edge(clk) then
            s8_klh <= KL_HI_ROM(to_integer(unsigned(s7_k(KW - 1 downto KLO))));
            s8_kll <= KL_LO_ROM(to_integer(unsigned(s7_k(KLO - 1 downto 0))));
            s9_kl  <= s8_klh + s8_kll;
            rf     := shift_left(resize(s9_x, RFW), C_WF_LN2 - C_WFX) - s9_kl;
            s10_r  <= rf(RFW - 1 downto C_WF_LN2 - C_WF_R);
        end if;
    end process p_r;

    x_d_in <= std_logic_vector(s4_x);
    u_x_delay : entity work.delay_line
        generic map (G_WIDTH => XW, G_DEPTH => 5)
        port map (clk => clk, d => x_d_in, q => x_d_out);
    s9_x <= signed(x_d_out);

    -- ------------------------------------------------------------------------
    -- s8-s9: exponent info for both normalization outcomes, delayed to s19
    -- ------------------------------------------------------------------------
    p_einfo : process (clk)
    begin
        if rising_edge(clk) then
            s8_k    <= s7_k;
            s9_info <= exp_info(s8_k, 127, G_SUBNORMALS) & exp_info(s8_k, 126, G_SUBNORMALS);
        end if;
    end process p_einfo;

    u_info_delay : entity work.delay_line
        generic map (G_WIDTH => s9_info'length, G_DEPTH => 10)
        port map (clk => clk, d => s9_info, q => s19_info);

    -- ------------------------------------------------------------------------
    -- s11-s13: R = A + Z; T = e^A (BRAM, 2 cycles), Z^2 (DSP), Z^3/6 (LUT ROM)
    -- ------------------------------------------------------------------------
    p_rom : process (clk)
    begin
        if rising_edge(clk) then
            s11_t <= C_EXP_ROM(to_integer(unsigned(s10_r(C_WF_R - 1 downto ZW))));
            s12_t <= s11_t;
        end if;
    end process p_rom;

    p_z : process (clk)
    begin
        if rising_edge(clk) then
            s11_zs <= unsigned(s10_r(ZW - 1 downto ZW - C_ZSQ_BITS));
            s12_sq <= s11_zs * s11_zs;
            s13_sq <= s12_sq;
            s11_h3 <= to_unsigned(C_CUBE_ROM(to_integer(unsigned(s10_r(ZW - 1 downto ZW - C_ZCUBE_BITS)))), C_CUBE_W);
            s12_h3 <= s11_h3;
            s13_h3 <= s12_h3;
        end if;
    end process p_z;

    z_d_in <= std_logic_vector(s10_r(ZW - 1 downto 0));
    u_z_delay : entity work.delay_line
        generic map (G_WIDTH => ZW, G_DEPTH => 3)
        port map (clk => clk, d => z_d_in, q => z_d_out);
    s13_z <= unsigned(z_d_out);

    -- ------------------------------------------------------------------------
    -- s14: P = Z + Z^2/2 + Z^3/6
    -- ------------------------------------------------------------------------
    p_p : process (clk)
    begin
        if rising_edge(clk) then
            s14_p <= resize(s13_z, PW) + resize(s13_sq(SQW - 1 downto SQSH), PW) + resize(s13_h3, PW);
        end if;
    end process p_p;

    u_t_delay1 : entity work.delay_line
        generic map (G_WIDTH => TW, G_DEPTH => 2)
        port map (clk => clk, d => s12_t, q => t_d1_out);
    s14_t <= unsigned(t_d1_out);

    -- ------------------------------------------------------------------------
    -- s15-s19: E = T + (T_m * P_m) >> TPSH
    -- ------------------------------------------------------------------------
    p_e : process (clk)
    begin
        if rising_edge(clk) then
            s15_tm <= s14_t(TW - 1 downto C_WF_T - C_T_MUL_FRAC);
            s15_pm <= s14_p(PW - 1 downto C_WF_R - C_P_MUL_FRAC);
            s16_tp <= s15_tm * s15_pm;
            s17_tp <= s16_tp;
            s18_tp <= s17_tp;
            s19_e  <= s18_t + resize(s18_tp(TPW - 1 downto TPSH), EW);
        end if;
    end process p_e;

    u_t_delay2 : entity work.delay_line
        generic map (G_WIDTH => TW, G_DEPTH => 4)
        port map (clk => clk, d => t_d1_out, q => t_d2_out);
    s18_t <= unsigned(t_d2_out);

    -- ------------------------------------------------------------------------
    -- s20: normalize to [1, 2), select the matching exponent info
    -- ------------------------------------------------------------------------
    p_norm : process (clk)
    begin
        if rising_edge(clk) then
            if s19_e(EW - 1) = '1' then
                s20_n    <= s19_e;
                s20_info <= s19_info(s19_info'high downto t_einfo'length);
            else
                s20_n    <= shift_left(s19_e, 1);
                s20_info <= s19_info(t_einfo'length - 1 downto 0);
            end if;
        end if;
    end process p_norm;

    -- ------------------------------------------------------------------------
    -- s21: denormalize: S = N >> d; rest = OR of all bits below the guard bit,
    -- i.e. N(RNDSH-2+d downto 0) (includes the bits shifted out)
    -- ------------------------------------------------------------------------
    p_denorm : process (clk)
        variable d    : natural range 0 to 31;
        variable mask : unsigned(EW - 1 downto 0);
    begin
        if rising_edge(clk) then
            d := to_integer(unsigned(s20_info(12 downto 8)));
            for i in mask'range loop
                mask(i) := '1' when i < RNDSH - 1 + d else '0';
            end loop;
            s21_s    <= shift_right(s20_n, d)(EW - 1 downto RNDSH - 1);
            s21_rest <= or (s20_n and mask);
            s21_info <= s20_info;
        end if;
    end process p_denorm;

    u_sp_delay : entity work.delay_line
        generic map (G_WIDTH => 2, G_DEPTH => 19)
        port map (clk => clk, d => s2_spec, q => sp_d_out);
    s21_spec <= sp_d_out;

    -- ------------------------------------------------------------------------
    -- s22: round to nearest even, pack, special-case mux
    -- (base << 23) + q: q holds the hidden bit, so a rounding carry ripples into
    -- the exponent (next binade, min normal or +inf)
    -- ------------------------------------------------------------------------
    p_round : process (clk)
        variable q  : unsigned(23 downto 0);
        variable up : unsigned(0 downto 0);
        variable y  : unsigned(30 downto 0);
    begin
        if rising_edge(clk) then
            q     := s21_s(EW - 1 downto RNDSH);
            up(0) := s21_s(RNDSH - 1) and (s21_rest or q(0));
            y     := shift_left(resize(unsigned(s21_info(7 downto 0)), 31), 23) + resize(q, 31) + up;

            if s21_spec = SP_NAN then
                s22_y <= FP_QNAN;
            elsif s21_spec = SP_INF or (s21_spec = SP_NONE and s21_info(14) = '1') then
                s22_y <= FP_PINF;
            elsif s21_spec = SP_ZERO or s21_info(13) = '1' then
                s22_y <= (others => '0');
            else
                s22_y <= '0' & std_logic_vector(y);
            end if;
        end if;
    end process p_round;

    o_y <= s22_y;

end architecture rtl;
