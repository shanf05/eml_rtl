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
    constant C_SUB_FP32_LATENCY : positive := 8;

    -- eml_node: both branches are aligned to the slower one, then subtracted
    constant C_EML_BRANCH_LATENCY : positive := maximum(C_EXP_FP32_LATENCY, C_LN_FP32_LATENCY);
    constant C_EML_LATENCY        : positive := C_EML_BRANCH_LATENCY + C_SUB_FP32_LATENCY;

    -- ln(y) handling of y <= 0 (NaN inputs always give NaN)
    type t_ln_domain is (
        LN_DOMAIN_IEEE,    -- y < 0 -> NaN, +-0 -> -inf
        LN_DOMAIN_ABS,     -- ln|y|, +-0 -> -inf
        LN_DOMAIN_CLAMP    -- y <= 0 (incl. -inf) treated as the smallest subnormal 2^-149
    );

end package eml_pkg;
