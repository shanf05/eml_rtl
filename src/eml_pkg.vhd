-- -----------------------------------------------------------------------------
-- eml_pkg.vhd - project wide constants of the EML operator blocks
--
-- The latencies are needed to delay-balance the exp(x) and ln(y) branches in
-- front of the subtractor of an EML node: eml(x, y) = exp(x) - ln(y).
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

package eml_pkg is

    -- clock cycles from i_x (sampled) to o_y (registered output) of exp_fp32
    constant C_EXP_FP32_LATENCY : positive := 22;

end package eml_pkg;
