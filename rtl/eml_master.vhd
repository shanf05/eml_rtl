-- -----------------------------------------------------------------------------
-- eml_master.vhd - EML master formula of depth G_DEPTH ([P1] Sec. 4.3) with
--                  snapped weights: a full binary tree of 2^D - 1 eml_node cells
--
--   * node i (heap order, root = 1) has children 2i (exp side) and 2i+1 (ln side)
--   * every node input selects (config code): 0 = constant 1, 1..NV = variable,
--     NV+1 = output of the child node (bottom nodes: constant 1). This is the
--     master formula alpha + beta*x + gamma*f with weights snapped to {0, 1}.
--   * input q = 2*(i-1) + j uses i_cfg(q*SELW + SELW-1 downto q*SELW),
--     SELW = eml_sel_width(G_NUM_VARS); the config is sampled together with the
--     data and travels down the pipeline -> a different tree can be evaluated
--     every clock cycle (inference with a fixed config or a hardware sieve)
--   * fully pipelined, 1 result / clock, latency eml_master_latency(G_DEPTH)
--   * G_PHASE: phase-bit mode (exact complex EML for snapped trees whose ln
--     inputs never carry +-i*pi), leaves are real; o_zp = phase of the result
--   * bit-exact to `fp32_model master` (verification/src/master_cli.cpp)
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;
use ieee.numeric_std.all;

use work.eml_pkg.all;
use work.exp_fp32_pkg.all;

entity eml_master is
    generic (
        G_DEPTH      : positive    := 4;
        G_NUM_VARS   : positive    := 2;                -- input variables x, y, ...
        G_PHASE      : boolean     := true;             -- phase-bit (+- i*pi) extension
        G_DOMAIN     : t_ln_domain := LN_DOMAIN_IEEE;   -- ln domain (only without G_PHASE)
        G_SUBNORMALS : boolean     := C_SUBNORMALS
    );
    port (
        clk     : in  std_logic;
        rst     : in  std_logic;                        -- sync, active high (valid chains only)
        i_valid : in  std_logic;
        i_vars  : in  std_logic_vector(32 * G_NUM_VARS - 1 downto 0);   -- var k at (32k+31 downto 32k)
        i_cfg   : in  std_logic_vector(eml_cfg_width(G_DEPTH, G_NUM_VARS) - 1 downto 0);
        o_valid : out std_logic;
        o_z     : out std_logic_vector(31 downto 0);
        o_zp    : out std_logic                         -- phase of z (G_PHASE)
    );
end entity eml_master;

architecture rtl of eml_master is

    constant N      : positive := 2 ** G_DEPTH - 1;
    constant SELW   : positive := eml_sel_width(G_NUM_VARS);
    constant LAT    : positive := C_EML_LATENCY;
    constant F_CODE : natural  := G_NUM_VARS + 1;
    constant BOTTOM : positive := 2 ** (G_DEPTH - 1);   -- first bottom node
    constant FP_ONE : std_logic_vector(31 downto 0) := x"3F800000";

    function ilog2(v : positive) return natural is
        variable r : natural := 0;
    begin
        while 2 ** (r + 1) <= v loop
            r := r + 1;
        end loop;
        return r;
    end function ilog2;

    type t_word_arr is array (natural range <>) of std_logic_vector(31 downto 0);
    type t_vars_arr is array (natural range <>) of std_logic_vector(32 * G_NUM_VARS - 1 downto 0);

    signal node_z  : t_word_arr(1 to N);
    signal node_zp : std_logic_vector(1 to N);
    signal node_v  : std_logic_vector(1 to N);
    signal vars_d  : t_vars_arr(0 to G_DEPTH - 1);      -- variables delayed by k * LAT

begin

    -- ------------------------------------------------------------------------
    -- variables for every tree level (shared delay chain)
    -- ------------------------------------------------------------------------
    vars_d(0) <= i_vars;
    gen_vdelay : for k in 1 to G_DEPTH - 1 generate
        u_vdelay : entity work.delay_line
            generic map (G_WIDTH => 32 * G_NUM_VARS, G_DEPTH => LAT)
            port map (clk => clk, d => vars_d(k - 1), q => vars_d(k));
    end generate gen_vdelay;

    -- ------------------------------------------------------------------------
    -- nodes
    -- ------------------------------------------------------------------------
    gen_node : for i in 1 to N generate
        constant K   : natural := G_DEPTH - 1 - ilog2(i);   -- levels below this node
        signal cfg_d : std_logic_vector(2 * SELW - 1 downto 0);
        signal in_w  : t_word_arr(0 to 1);
        signal in_p  : std_logic_vector(0 to 1);
        signal v_in  : std_logic;
    begin
        -- this node's two select fields, delayed to the node's start time
        u_cfg_delay : entity work.delay_line
            generic map (G_WIDTH => 2 * SELW, G_DEPTH => K * LAT)
            port map (clk => clk, d => i_cfg(2 * i * SELW - 1 downto 2 * (i - 1) * SELW), q => cfg_d);

        gen_inputs : for j in 0 to 1 generate
            p_mux : process (all)
                variable code : natural;
            begin
                code    := to_integer(unsigned(cfg_d(j * SELW + SELW - 1 downto j * SELW)));
                in_w(j) <= FP_ONE;
                in_p(j) <= '0';
                if code >= 1 and code <= G_NUM_VARS then
                    in_w(j) <= vars_d(K)(32 * code - 1 downto 32 * (code - 1));
                elsif code = F_CODE and i < BOTTOM then
                    in_w(j) <= node_z(minimum(2 * i + j, N));     -- minimum(): static range for bottom nodes
                    in_p(j) <= node_zp(minimum(2 * i + j, N));
                end if;
            end process p_mux;
        end generate gen_inputs;

        gen_vbottom : if i >= BOTTOM generate
            v_in <= i_valid;
        else generate
            v_in <= node_v(2 * i);                                -- children have equal latency
        end generate gen_vbottom;

        u_node : entity work.eml_node
            generic map (G_DOMAIN => G_DOMAIN, G_SUBNORMALS => G_SUBNORMALS, G_PHASE => G_PHASE)
            port map (clk => clk, rst => rst, i_valid => v_in, i_x => in_w(0), i_y => in_w(1),
                      i_xp => in_p(0), i_yp => in_p(1),
                      o_valid => node_v(i), o_z => node_z(i), o_zp => node_zp(i));
    end generate gen_node;

    o_valid <= node_v(1);
    o_z     <= node_z(1);
    o_zp    <= node_zp(1);

end architecture rtl;
