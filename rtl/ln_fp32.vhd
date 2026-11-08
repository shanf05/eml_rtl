-- -----------------------------------------------------------------------------
-- ln_fp32.vhd - fully pipelined FP32 natural logarithm, 1 result / clock
--
-- Bit-exact implementation of verification/src/ln_fp32_model.cpp (all widths,
-- constants and ROMs come from the generated ln_fp32_pkg).
--   * faithful rounding (< 1 ulp) for all 2^32 inputs, ~99.9999 % correctly rounded
--   * full relative accuracy for y close to 1 (no cancellation, see the model)
--   * G_DOMAIN: IEEE (y < 0 -> NaN, +-0 -> -inf) / ABS (ln|y|) / CLAMP (y <= 0 -> ln 2^-149)
--   * fixed latency C_LN_FP32_LATENCY, no handshake; o_valid = delayed i_valid
--   * rst only clears the valid chain, the datapath has no reset
--
-- Pipeline (sN = register stage N):
--   s1      input register
--   s2      domain substitution, special cases
--   s3-s4   normalize subnormals (LZC + shift): y = M24 * 2^(E-23)
--   s5      re-center M (M >= ~sqrt(2) -> M/2, E+1), both candidates of i1
--   s6-s7   ROM 1 (BRAM): A1, L1;  E*ln2 from two LUT ROMs
--   s8-s10  M24 * A1                                   (1 DSP)
--   s11     Z1 = Y1 - 1
--   s12-s13 ROM 2 (BRAM): d2, L2
--   s14-s16 Z2/4 = trunc(Z1) * d2 + Z1*2^(w2-2) + d2*2^(f1-2)   (1 DSP, C port)
--   s17-s19 Z2^2                                        (1 DSP)
--   s8,s14,s17,s20  accumulator  E*ln2 + L1 + L2 + Z2 - Z2^2/2
--   s21     |acc|, sign, zero
--   s22     leading-zero count
--   s23     normalize shift, sticky
--   s24     round to nearest even, pack, special-case mux
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;
use work.ln_fp32_pkg.all;

entity ln_fp32 is
    generic (
        G_DOMAIN : t_ln_domain := LN_DOMAIN_IEEE
    );
    port (
        clk     : in  std_logic;
        rst     : in  std_logic;                      -- sync, active high (valid chain only)
        i_valid : in  std_logic;
        i_x     : in  std_logic_vector(31 downto 0);
        o_valid : out std_logic;
        o_y     : out std_logic_vector(31 downto 0)
    );
end entity ln_fp32;

architecture rtl of ln_fp32 is

    -- ------------------------------------------------------------------------
    -- derived widths
    -- ------------------------------------------------------------------------
    constant EW    : natural := 9;                                -- E in [-149, 128] (signed)
    constant ELO   : natural := 5;                                -- E = E_hi * 2^ELO + E_lo
    constant EHI   : natural := EW - ELO;
    constant I1W   : natural := C_LN_A1 + 1;                      -- ROM 1 address
    constant F1    : natural := 24 + C_LN_W1;                     -- fraction bits of Y1 / Z1
    constant PW1   : natural := 24 + C_LN_A1W;                    -- M24 * A1
    constant Z1W   : natural := C_LN_I2_BITS + F1 - C_LN_B2;      -- Z1 (signed), |Z1| < 2^-7
    constant Z1TW  : natural := Z1W - (F1 - C_LN_Z1T_FRAC);       -- trunc(Z1) at the multiplier
    constant F2    : natural := F1 + C_LN_W2;                     -- fraction bits of Z2
    constant Z2SH  : natural := F1 - C_LN_Z1T_FRAC;               -- Z2 = (DSP result) << Z2SH
    constant Z2W   : natural := F2 - C_LN_B2 + 1;                 -- Z2 (signed), |Z2| < 2^-b2
    constant Z2QW  : natural := Z2W - Z2SH;                       -- DSP result (Z2 >> Z2SH)
    constant ZQW   : natural := Z2W - (F2 - C_LN_ZSQ_FRAC);       -- Z2 at the squarer (signed)
    constant SQW   : natural := 2 * ZQW;
    constant H2SH  : natural := 2 * C_LN_ZSQ_FRAC + 1 - C_LN_WF_ACC;
    constant ACCW  : natural := 1 + 7 + C_LN_WF_ACC;              -- |ln y| < 104
    constant MAGW  : natural := ACCW - 1;
    constant MSB0  : natural := C_LN_MIN_MSB;                     -- lowest possible leading one
    constant LZW   : natural := 5;                                -- lz in [0, MAGW-1-MSB0]
    constant GPOS  : natural := MAGW - 1 - 24;                    -- guard bit after normalization
    constant DSPC  : natural := 48;                               -- DSP48E1 C / P width

    constant SP_NONE : std_logic_vector(1 downto 0) := "00";
    constant SP_NINF : std_logic_vector(1 downto 0) := "01";
    constant SP_PINF : std_logic_vector(1 downto 0) := "10";
    constant SP_NAN  : std_logic_vector(1 downto 0) := "11";

    constant FP_QNAN : std_logic_vector(31 downto 0) := x"7FC00000";
    constant FP_PINF : std_logic_vector(31 downto 0) := x"7F800000";
    constant FP_NINF : std_logic_vector(31 downto 0) := x"FF800000";

    -- ------------------------------------------------------------------------
    -- E*ln2 = E_hi*2^ELO*ln2 + E_lo*ln2 (exact), two small LUT ROMs
    -- ------------------------------------------------------------------------
    type t_eln2_rom is array (natural range <>) of signed(ACCW - 1 downto 0);

    function rom_size(hi : boolean) return natural is
    begin
        if hi then
            return 2 ** EHI;
        end if;
        return 2 ** ELO;
    end function rom_size;

    function eln2_rom(hi : boolean) return t_eln2_rom is
        constant N    : natural := rom_size(hi);
        variable rom  : t_eln2_rom(0 to N - 1);
        variable ev   : integer;
        variable prod : signed(16 + C_LN_WF_ACC downto 0);
    begin
        for i in rom'range loop
            if hi then   -- index = two's complement E_hi, weight 2^ELO
                ev := (i - N * boolean'pos(i >= N / 2)) * 2 ** ELO;
            else
                ev := i;
            end if;
            prod   := to_signed(ev, 16) * signed('0' & C_LN_LN2);
            rom(i) := resize(prod, ACCW);
        end loop;
        return rom;
    end function eln2_rom;

    constant ELN2_HI_ROM : t_eln2_rom := eln2_rom(true);
    constant ELN2_LO_ROM : t_eln2_rom := eln2_rom(false);

    -- leading-zero count of v(v'high downto MSB0): number of zeros above the leading one
    function lzc(v : unsigned(MAGW - 1 downto 0)) return natural is
    begin
        for i in MAGW - 1 downto MSB0 loop
            if v(i) = '1' then
                return MAGW - 1 - i;
            end if;
        end loop;
        return MAGW - 1 - MSB0;
    end function lzc;

    attribute use_dsp   : string;
    attribute rom_style : string;

    -- ------------------------------------------------------------------------
    -- pipeline registers
    -- ------------------------------------------------------------------------
    signal valid_sr : std_logic_vector(1 to C_LN_FP32_LATENCY) := (others => '0');

    signal s1_x     : std_logic_vector(31 downto 0);

    signal s2_e     : unsigned(7 downto 0);
    signal s2_m     : unsigned(22 downto 0);
    signal s2_spec  : std_logic_vector(1 downto 0);

    signal s3_e     : unsigned(7 downto 0);
    signal s3_m     : unsigned(22 downto 0);
    signal s3_sh    : natural range 0 to 31;

    signal s4_m24   : unsigned(23 downto 0);
    signal s4_e     : signed(EW - 1 downto 0);

    signal s5_m24   : unsigned(23 downto 0);
    signal s5_e     : signed(EW - 1 downto 0);
    signal s5_rc    : std_logic;
    signal s5_i1rc  : unsigned(I1W - 1 downto 0);         -- i1 if re-centered
    signal s5_i1nr  : unsigned(I1W - 1 downto 0);         -- i1 if not

    signal s6_rom1  : std_logic_vector(C_LN_A1W + C_LN_L1W - 1 downto 0);
    signal s7_rom1  : std_logic_vector(C_LN_A1W + C_LN_L1W - 1 downto 0);
    attribute rom_style of s6_rom1 : signal is "block";
    signal s6_elh   : signed(ACCW - 1 downto 0);
    signal s6_ell   : signed(ACCW - 1 downto 0);
    attribute rom_style of s6_elh : signal is "distributed";
    attribute rom_style of s6_ell : signal is "distributed";
    signal s7_eln2  : signed(ACCW - 1 downto 0);

    signal s7_m24   : unsigned(23 downto 0);
    signal s8_m24   : unsigned(23 downto 0);
    signal s8_a1    : unsigned(C_LN_A1W - 1 downto 0);
    signal s9_p1    : unsigned(PW1 - 1 downto 0);
    signal s10_p1   : unsigned(PW1 - 1 downto 0);
    attribute use_dsp of s9_p1 : signal is "yes";
    signal s10_rc   : std_logic;

    signal s8_acc   : signed(ACCW - 1 downto 0);          -- E*ln2 + L1
    signal s13_acc  : signed(ACCW - 1 downto 0);

    signal s11_z1   : signed(Z1W - 1 downto 0);
    signal s13_z1   : signed(Z1W - 1 downto 0);

    signal s12_rom2 : std_logic_vector(C_LN_D2W + C_LN_L2W - 1 downto 0);
    signal s13_rom2 : std_logic_vector(C_LN_D2W + C_LN_L2W - 1 downto 0);
    attribute rom_style of s12_rom2 : signal is "block";

    signal s14_acc  : signed(ACCW - 1 downto 0);          -- + L2
    signal s16_acc  : signed(ACCW - 1 downto 0);
    signal s14_z1t  : signed(Z1TW - 1 downto 0);
    signal s14_d2   : signed(C_LN_D2W - 1 downto 0);
    signal s14_c    : signed(DSPC - 1 downto 0);
    signal s15_m2   : signed(Z1TW + C_LN_D2W - 1 downto 0);
    signal s15_c    : signed(DSPC - 1 downto 0);
    signal s16_z2q  : signed(DSPC - 1 downto 0);
    attribute use_dsp of s15_m2  : signal is "yes";
    attribute use_dsp of s16_z2q : signal is "yes";

    signal s17_acc  : signed(ACCW - 1 downto 0);          -- + Z2
    signal s19_acc  : signed(ACCW - 1 downto 0);
    signal s17_zq   : signed(ZQW - 1 downto 0);
    signal s18_sq   : signed(SQW - 1 downto 0);
    signal s19_sq   : signed(SQW - 1 downto 0);
    attribute use_dsp of s18_sq : signal is "yes";

    signal s20_acc  : signed(ACCW - 1 downto 0);          -- - Z2^2/2

    signal s21_mag  : unsigned(MAGW - 1 downto 0);
    signal s21_neg  : std_logic;
    signal s21_zero : std_logic;

    signal s22_mag  : unsigned(MAGW - 1 downto 0);
    signal s22_lz   : natural range 0 to 2 ** LZW - 1;
    signal s22_neg  : std_logic;
    signal s22_zero : std_logic;

    signal s23_n    : unsigned(MAGW - 1 downto GPOS);     -- q & guard
    signal s23_rest : std_logic;
    signal s23_base : unsigned(7 downto 0);
    signal s23_neg  : std_logic;
    signal s23_zero : std_logic;
    signal s23_spec : std_logic_vector(1 downto 0);

    signal s24_y    : std_logic_vector(31 downto 0);

    -- delay line taps (slv)
    signal m24_d_in, m24_d_out : std_logic_vector(23 downto 0);
    signal rc_d_in, rc_d_out   : std_logic_vector(0 downto 0);
    signal acc1_d_in, acc1_d_out : std_logic_vector(ACCW - 1 downto 0);
    signal acc2_d_in, acc2_d_out : std_logic_vector(ACCW - 1 downto 0);
    signal acc3_d_in, acc3_d_out : std_logic_vector(ACCW - 1 downto 0);
    signal z1_d_in, z1_d_out   : std_logic_vector(Z1W - 1 downto 0);
    signal sp_d_out            : std_logic_vector(1 downto 0);

begin

    assert Z1TW <= 25 and C_LN_D2W <= 18 report "ln_fp32: Z1*d2 exceeds one DSP48E1" severity failure;
    assert ZQW <= 18 report "ln_fp32: Z2^2 exceeds one DSP48E1" severity failure;
    assert PW1 <= 48 and Z2QW <= DSPC report "ln_fp32: DSP width exceeded" severity failure;
    assert C_LN_WF_L1 = C_LN_WF_ACC and C_LN_WF_L2 <= C_LN_WF_ACC and F2 <= C_LN_WF_ACC
        report "ln_fp32: unsupported fraction widths" severity failure;
    assert MAGW - 1 - MSB0 < 2 ** LZW report "ln_fp32: LZC range exceeds 5 bits" severity failure;

    -- ------------------------------------------------------------------------
    -- valid chain (the only reset in the design)
    -- ------------------------------------------------------------------------
    p_valid : process (clk)
    begin
        if rising_edge(clk) then
            if rst = '1' then
                valid_sr <= (others => '0');
            else
                valid_sr <= i_valid & valid_sr(1 to C_LN_FP32_LATENCY - 1);
            end if;
        end if;
    end process p_valid;

    o_valid <= valid_sr(C_LN_FP32_LATENCY);

    -- ------------------------------------------------------------------------
    -- s1-s5: input, domain substitution, special cases, normalize, re-center
    -- ------------------------------------------------------------------------
    p_front : process (clk)
        variable xs   : std_logic_vector(31 downto 0);
        variable e    : unsigned(7 downto 0);
        variable m    : unsigned(22 downto 0);
        variable nan  : boolean;
        variable mr   : unsigned(24 downto 0);
    begin
        if rising_edge(clk) then
            -- s1
            s1_x <= i_x;

            -- s2: substitution (ABS: clear sign, CLAMP: y <= 0 -> 0x00000001)
            xs  := s1_x;
            nan := s1_x(30 downto 23) = x"FF" and unsigned(s1_x(22 downto 0)) /= 0;
            if not nan then
                if G_DOMAIN = LN_DOMAIN_ABS then
                    xs(31) := '0';
                elsif G_DOMAIN = LN_DOMAIN_CLAMP and (s1_x(31) = '1' or unsigned(s1_x(30 downto 0)) = 0) then
                    xs := x"00000001";
                end if;
            end if;
            e := unsigned(xs(30 downto 23));
            m := unsigned(xs(22 downto 0));
            s2_e <= e;
            s2_m <= m;
            if nan then
                s2_spec <= SP_NAN;
            elsif e = 0 and m = 0 then
                s2_spec <= SP_NINF;                            -- +-0
            elsif xs(31) = '1' then
                s2_spec <= SP_NAN;                             -- y < 0 (IEEE)
            elsif e = x"FF" then
                s2_spec <= SP_PINF;
            else
                s2_spec <= SP_NONE;
            end if;

            -- s3: leading zeros of the 24 bit significand (subnormals)
            s3_e  <= s2_e;
            s3_m  <= s2_m;
            s3_sh <= 23;
            for i in 0 to 22 loop                              -- last match = highest '1'
                if s2_m(i) = '1' then
                    s3_sh <= 23 - i;
                end if;
            end loop;

            -- s4: y = M24 * 2^(E-23)
            if s3_e /= 0 then
                s4_m24 <= '1' & s3_m;
                s4_e   <= signed(resize(s3_e, EW)) - 127;
            else
                s4_m24 <= shift_left('0' & s3_m, s3_sh);
                s4_e   <= to_signed(-126 - s3_sh, EW);
            end if;

            -- s5: re-center; i1 = round(Mr * 2^a1) for both cases (Mr24 = M24 or 2*M24)
            s5_m24 <= s4_m24;
            if s4_m24(23 downto 22 - C_LN_A1) >= C_LN_THR then
                s5_rc <= '1';
                s5_e  <= s4_e + 1;
            else
                s5_rc <= '0';
                s5_e  <= s4_e;
            end if;
            mr      := resize(s4_m24, 25) + 2 ** (23 - C_LN_A1);
            s5_i1rc <= resize(mr(24 downto 24 - C_LN_A1), I1W);
            mr      := resize(s4_m24, 25) + 2 ** (22 - C_LN_A1);
            s5_i1nr <= resize(mr(24 downto 23 - C_LN_A1), I1W);
        end if;
    end process p_front;

    -- ------------------------------------------------------------------------
    -- s6-s7: ROM 1 (A1, L1), E*ln2
    -- ------------------------------------------------------------------------
    p_rom1 : process (clk)
        variable i1 : unsigned(I1W - 1 downto 0);
    begin
        if rising_edge(clk) then
            i1      := s5_i1rc when s5_rc = '1' else s5_i1nr;
            s6_rom1 <= C_LN_ROM1(to_integer(i1));
            s7_rom1 <= s6_rom1;
            s6_elh  <= ELN2_HI_ROM(to_integer(unsigned(s5_e(EW - 1 downto ELO))));
            s6_ell  <= ELN2_LO_ROM(to_integer(unsigned(s5_e(ELO - 1 downto 0))));
            s7_eln2 <= s6_elh + s6_ell;
        end if;
    end process p_rom1;

    m24_d_in <= std_logic_vector(s5_m24);
    u_m24_delay : entity work.delay_line
        generic map (G_WIDTH => 24, G_DEPTH => 2)
        port map (clk => clk, d => m24_d_in, q => m24_d_out);
    s7_m24 <= unsigned(m24_d_out);

    rc_d_in(0) <= s5_rc;
    u_rc_delay : entity work.delay_line
        generic map (G_WIDTH => 1, G_DEPTH => 5)
        port map (clk => clk, d => rc_d_in, q => rc_d_out);
    s10_rc <= rc_d_out(0);

    -- ------------------------------------------------------------------------
    -- s8-s11: Y1 = Mr * A1 = M24 * A1 * (1 or 2); Z1 = Y1 - 1 (mod 2^Z1W)
    -- ------------------------------------------------------------------------
    p_y1 : process (clk)
    begin
        if rising_edge(clk) then
            s8_m24 <= s7_m24;
            s8_a1  <= unsigned(s7_rom1(C_LN_A1W + C_LN_L1W - 1 downto C_LN_L1W));
            s9_p1  <= s8_m24 * s8_a1;
            s10_p1 <= s9_p1;
            if s10_rc = '1' then
                s11_z1 <= signed(s10_p1(Z1W - 1 downto 0));
            else
                s11_z1 <= signed(s10_p1(Z1W - 2 downto 0) & '0');
            end if;
            -- accumulator: E*ln2 + L1
            s8_acc <= s7_eln2 + resize(signed(s7_rom1(C_LN_L1W - 1 downto 0)), ACCW);
        end if;
    end process p_y1;

    acc1_d_in <= std_logic_vector(s8_acc);
    u_acc1_delay : entity work.delay_line
        generic map (G_WIDTH => ACCW, G_DEPTH => 5)
        port map (clk => clk, d => acc1_d_in, q => acc1_d_out);
    s13_acc <= signed(acc1_d_out);

    -- ------------------------------------------------------------------------
    -- s12-s13: ROM 2 (d2, L2), i2 = round(Z1 * 2^b2)
    -- ------------------------------------------------------------------------
    p_rom2 : process (clk)
        variable i2 : signed(Z1W - (F1 - C_LN_B2) + 1 downto 0);
    begin
        if rising_edge(clk) then
            i2       := resize(s11_z1(Z1W - 1 downto F1 - C_LN_B2 - 1), i2'length) + 1;
            s12_rom2 <= C_LN_ROM2(to_integer(unsigned(i2(C_LN_I2_BITS downto 1))));
            s13_rom2 <= s12_rom2;
        end if;
    end process p_rom2;

    z1_d_in <= std_logic_vector(s11_z1);
    u_z1_delay : entity work.delay_line
        generic map (G_WIDTH => Z1W, G_DEPTH => 2)
        port map (clk => clk, d => z1_d_in, q => z1_d_out);
    s13_z1 <= signed(z1_d_out);

    -- ------------------------------------------------------------------------
    -- s14-s16: Z2 / 2^Z2SH = trunc(Z1) * d2 + Z1 * 2^(w2-Z2SH) + d2 * 2^(f1-Z2SH)
    --          (A*B + C in one DSP48E1: AREG/BREG/CREG, MREG, PREG)
    -- ------------------------------------------------------------------------
    p_z2 : process (clk)
        variable d2 : signed(C_LN_D2W - 1 downto 0);
    begin
        if rising_edge(clk) then
            d2      := signed(s13_rom2(C_LN_D2W + C_LN_L2W - 1 downto C_LN_L2W));
            s14_z1t <= s13_z1(Z1W - 1 downto Z2SH);
            s14_d2  <= d2;
            s14_c   <= shift_left(resize(s13_z1, DSPC), C_LN_W2 - Z2SH) + shift_left(resize(d2, DSPC), F1 - Z2SH);
            s15_m2  <= s14_z1t * s14_d2;
            s15_c   <= s14_c;
            s16_z2q <= resize(s15_m2, DSPC) + s15_c;
            -- accumulator: + L2
            s14_acc <= s13_acc + shift_left(resize(signed(s13_rom2(C_LN_L2W - 1 downto 0)), ACCW), C_LN_WF_ACC - C_LN_WF_L2);
        end if;
    end process p_z2;

    acc2_d_in <= std_logic_vector(s14_acc);
    u_acc2_delay : entity work.delay_line
        generic map (G_WIDTH => ACCW, G_DEPTH => 2)
        port map (clk => clk, d => acc2_d_in, q => acc2_d_out);
    s16_acc <= signed(acc2_d_out);

    -- ------------------------------------------------------------------------
    -- s17-s20: Z2^2 (DSP), accumulator + Z2 - Z2^2/2
    -- ------------------------------------------------------------------------
    p_sq : process (clk)
    begin
        if rising_edge(clk) then
            -- zq = Z2 >> (F2 - zsq_frac) = z2q >> (F2 - zsq_frac - Z2SH)
            s17_zq  <= resize(shift_right(s16_z2q, F2 - C_LN_ZSQ_FRAC - Z2SH), ZQW);
            s18_sq  <= s17_zq * s17_zq;
            s19_sq  <= s18_sq;
            s17_acc <= s16_acc + shift_left(resize(s16_z2q, ACCW), Z2SH + C_LN_WF_ACC - F2);
            s20_acc <= s19_acc - resize(shift_right(s19_sq, H2SH), ACCW);
        end if;
    end process p_sq;

    acc3_d_in <= std_logic_vector(s17_acc);
    u_acc3_delay : entity work.delay_line
        generic map (G_WIDTH => ACCW, G_DEPTH => 2)
        port map (clk => clk, d => acc3_d_in, q => acc3_d_out);
    s19_acc <= signed(acc3_d_out);

    -- ------------------------------------------------------------------------
    -- s21-s24: |acc|, LZC, normalize, round to nearest even, pack
    -- ------------------------------------------------------------------------
    p_back : process (clk)
        variable mask : unsigned(MAGW - 1 downto 0);
        variable av   : signed(ACCW - 1 downto 0);
        variable q    : unsigned(23 downto 0);
        variable up   : unsigned(0 downto 0);
        variable y    : unsigned(30 downto 0);
    begin
        if rising_edge(clk) then
            -- s21
            s21_neg  <= s20_acc(ACCW - 1);
            s21_zero <= '1' when s20_acc = 0 else '0';
            av       := abs s20_acc;
            s21_mag  <= unsigned(av(MAGW - 1 downto 0));

            -- s22
            s22_mag  <= s21_mag;
            s22_lz   <= lzc(s21_mag);
            s22_neg  <= s21_neg;
            s22_zero <= s21_zero;

            -- s23: leading one -> bit MAGW-1; rest = OR of all bits below the guard
            for i in mask'range loop
                mask(i) := '1' when i < GPOS - s22_lz else '0';
            end loop;
            s23_n    <= shift_left(s22_mag, s22_lz)(MAGW - 1 downto GPOS);
            s23_rest <= or (s22_mag and mask);
            s23_base <= to_unsigned(MAGW - 1 - C_LN_WF_ACC + 126 - s22_lz, 8);   -- be - 1
            s23_neg  <= s22_neg;
            s23_zero <= s22_zero;

            -- s24
            q     := s23_n(MAGW - 1 downto GPOS + 1);
            up(0) := s23_n(GPOS) and (s23_rest or q(0));
            y     := shift_left(resize(s23_base, 31), 23) + resize(q, 31) + up;
            if s23_spec = SP_NAN then
                s24_y <= FP_QNAN;
            elsif s23_spec = SP_NINF then
                s24_y <= FP_NINF;
            elsif s23_spec = SP_PINF then
                s24_y <= FP_PINF;
            elsif s23_zero = '1' then
                s24_y <= (others => '0');                     -- ln(1) = +0
            else
                s24_y <= s23_neg & std_logic_vector(y);
            end if;
        end if;
    end process p_back;

    u_sp_delay : entity work.delay_line
        generic map (G_WIDTH => 2, G_DEPTH => 21)
        port map (clk => clk, d => s2_spec, q => sp_d_out);
    s23_spec <= sp_d_out;

    o_y <= s24_y;

end architecture rtl;
