-- -----------------------------------------------------------------------------
-- eml_search_bd.vhd - block design (module reference) shell of eml_search
--
-- Plain VHDL-93 (IP integrator rejects VHDL-2008 module-reference tops), same
-- ports as eml_search; scripts/zynq_build.tcl sets the file type to VHDL.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

entity eml_search_bd is
    generic (
        G_DEPTH        : positive := 4;
        G_LOG2_SAMPLES : positive := 12;
        G_LOG2_CFGS    : positive := 12
    );
    port (
        aclk          : in  std_logic;
        aresetn       : in  std_logic;
        s_axi_awaddr  : in  std_logic_vector(7 downto 0);
        s_axi_awprot  : in  std_logic_vector(2 downto 0);
        s_axi_awvalid : in  std_logic;
        s_axi_awready : out std_logic;
        s_axi_wdata   : in  std_logic_vector(31 downto 0);
        s_axi_wstrb   : in  std_logic_vector(3 downto 0);
        s_axi_wvalid  : in  std_logic;
        s_axi_wready  : out std_logic;
        s_axi_bresp   : out std_logic_vector(1 downto 0);
        s_axi_bvalid  : out std_logic;
        s_axi_bready  : in  std_logic;
        s_axi_araddr  : in  std_logic_vector(7 downto 0);
        s_axi_arprot  : in  std_logic_vector(2 downto 0);
        s_axi_arvalid : in  std_logic;
        s_axi_arready : out std_logic;
        s_axi_rdata   : out std_logic_vector(31 downto 0);
        s_axi_rresp   : out std_logic_vector(1 downto 0);
        s_axi_rvalid  : out std_logic;
        s_axi_rready  : in  std_logic;
        o_irq         : out std_logic
    );

    attribute X_INTERFACE_INFO      : string;
    attribute X_INTERFACE_PARAMETER : string;
    attribute X_INTERFACE_INFO of aclk         : signal is "xilinx.com:signal:clock:1.0 aclk CLK";
    attribute X_INTERFACE_PARAMETER of aclk    : signal is "ASSOCIATED_BUSIF s_axi, ASSOCIATED_RESET aresetn";
    attribute X_INTERFACE_INFO of aresetn      : signal is "xilinx.com:signal:reset:1.0 aresetn RST";
    attribute X_INTERFACE_PARAMETER of aresetn : signal is "POLARITY ACTIVE_LOW";
    attribute X_INTERFACE_INFO of o_irq        : signal is "xilinx.com:signal:interrupt:1.0 o_irq INTERRUPT";
    attribute X_INTERFACE_PARAMETER of o_irq   : signal is "SENSITIVITY LEVEL_HIGH";
end entity eml_search_bd;

architecture rtl of eml_search_bd is
begin

    u_eml_search : entity work.eml_search
        generic map (G_DEPTH => G_DEPTH, G_LOG2_SAMPLES => G_LOG2_SAMPLES, G_LOG2_CFGS => G_LOG2_CFGS)
        port map (
            aclk => aclk, aresetn => aresetn,
            s_axi_awaddr => s_axi_awaddr, s_axi_awprot => s_axi_awprot, s_axi_awvalid => s_axi_awvalid,
            s_axi_awready => s_axi_awready, s_axi_wdata => s_axi_wdata, s_axi_wstrb => s_axi_wstrb,
            s_axi_wvalid => s_axi_wvalid, s_axi_wready => s_axi_wready, s_axi_bresp => s_axi_bresp,
            s_axi_bvalid => s_axi_bvalid, s_axi_bready => s_axi_bready, s_axi_araddr => s_axi_araddr,
            s_axi_arprot => s_axi_arprot, s_axi_arvalid => s_axi_arvalid, s_axi_arready => s_axi_arready,
            s_axi_rdata => s_axi_rdata, s_axi_rresp => s_axi_rresp, s_axi_rvalid => s_axi_rvalid,
            s_axi_rready => s_axi_rready, o_irq => o_irq);

end architecture rtl;
