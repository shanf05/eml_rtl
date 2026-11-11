-- -----------------------------------------------------------------------------
-- eml_pkg.vhd - project wide constants and types of the EML operator blocks
--
-- The latencies are needed to delay-balance the exp(x) and ln(y) branches in
-- front of the subtractor of an EML node: eml(x, y) = exp(x) - ln(y).
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

package eml_pkg is

    -- clock cycles from input (sampled) to output (registered)
    constant C_EXP_FP32_LATENCY : positive := 22;
    constant C_LN_FP32_LATENCY  : positive := 24;
    constant C_SUB_FP32_LATENCY : positive := 8;      -- standalone fp32_sub (with input register)

    -- eml_node: both branches are aligned to the slower one, then subtracted; the exp / ln
    -- outputs are registered, so the subtractor runs without its input register (-1 cycle)
    constant C_EML_BRANCH_LATENCY : positive := maximum(C_EXP_FP32_LATENCY, C_LN_FP32_LATENCY);
    constant C_EML_LATENCY        : positive := C_EML_BRANCH_LATENCY + C_SUB_FP32_LATENCY - 1;

    -- ln(y) handling of y <= 0 (NaN inputs always give NaN)
    type t_ln_domain is (
        LN_DOMAIN_IEEE,    -- y < 0 -> NaN, +-0 -> -inf
        LN_DOMAIN_ABS,     -- ln|y|, +-0 -> -inf
        LN_DOMAIN_CLAMP    -- y <= 0 (incl. -inf) treated as the smallest subnormal 2^-149
    );

    -- eml_master (master formula of depth D with NV input variables)
    --   select code per node input: 0 = constant 1, 1..NV = variable, NV+1 = child output
    function fp32_sub_latency(in_reg : boolean) return positive;
    function eml_sel_width(num_vars : positive) return positive;
    function eml_cfg_width(depth : positive; num_vars : positive) return positive;
    function eml_master_latency(depth : positive) return positive;

end package eml_pkg;

package body eml_pkg is

    function fp32_sub_latency(in_reg : boolean) return positive is
    begin
        if in_reg then
            return C_SUB_FP32_LATENCY;
        end if;
        return C_SUB_FP32_LATENCY - 1;
    end function fp32_sub_latency;

    function eml_sel_width(num_vars : positive) return positive is
        variable w : positive := 1;
    begin
        while 2 ** w < num_vars + 2 loop
            w := w + 1;
        end loop;
        return w;
    end function eml_sel_width;

    function eml_cfg_width(depth : positive; num_vars : positive) return positive is
    begin
        return 2 * (2 ** depth - 1) * eml_sel_width(num_vars);
    end function eml_cfg_width;

    function eml_master_latency(depth : positive) return positive is
    begin
        return depth * C_EML_LATENCY;
    end function eml_master_latency;

end package body eml_pkg;
