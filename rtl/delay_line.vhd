-- -----------------------------------------------------------------------------
-- delay_line.vhd - fixed delay without reset (maps to SRL16/SRL32 + FF)
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

entity delay_line is
    generic (
        G_WIDTH : positive;
        G_DEPTH : natural            -- 0 = pass through
    );
    port (
        clk : in  std_logic;
        d   : in  std_logic_vector(G_WIDTH - 1 downto 0);
        q   : out std_logic_vector(G_WIDTH - 1 downto 0)
    );
end entity delay_line;

architecture rtl of delay_line is
    type t_stages is array (natural range <>) of std_logic_vector(G_WIDTH - 1 downto 0);
begin

    g_wire : if G_DEPTH = 0 generate
        q <= d;
    end generate g_wire;

    g_delay : if G_DEPTH > 0 generate
        signal sr : t_stages(1 to G_DEPTH);
    begin
        process (clk)
        begin
            if rising_edge(clk) then
                sr <= d & sr(1 to G_DEPTH - 1);
            end if;
        end process;
        q <= sr(G_DEPTH);
    end generate g_delay;

end architecture rtl;
