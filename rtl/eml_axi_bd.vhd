-- -----------------------------------------------------------------------------
-- eml_axi_bd.vhd - block design (module reference) shell of eml_axi
--
-- Vivado IP integrator does not accept a VHDL-2008 file as the top of a module
-- reference, so this file is plain VHDL-93 (scripts/zynq_build.tcl sets its type)
-- and only instantiates the VHDL-2008 implementation eml_axi. Same ports.
-- -----------------------------------------------------------------------------
library ieee;
use ieee.std_logic_1164.all;

entity eml_axi_bd is
    generic (
        G_DEPTH      : positive := 4;
        G_NUM_VARS   : positive := 2;
        G_PHASE      : boolean  := true;
        G_FIFO_DEPTH : positive := 256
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
        s_axis_tdata  : in  std_logic_vector(63 downto 0);
        s_axis_tkeep  : in  std_logic_vector(7 downto 0);
        s_axis_tlast  : in  std_logic;
        s_axis_tvalid : in  std_logic;
        s_axis_tready : out std_logic;
        m_axis_tdata  : out std_logic_vector(63 downto 0);
        m_axis_tkeep  : out std_logic_vector(7 downto 0);
        m_axis_tlast  : out std_logic;
        m_axis_tvalid : out std_logic;
        m_axis_tready : in  std_logic
    );

    -- IP integrator: clock / reset / bus association
    attribute X_INTERFACE_INFO      : string;
    attribute X_INTERFACE_PARAMETER : string;
    attribute X_INTERFACE_INFO of aclk         : signal is "xilinx.com:signal:clock:1.0 aclk CLK";
    attribute X_INTERFACE_PARAMETER of aclk    : signal is "ASSOCIATED_BUSIF s_axi:s_axis:m_axis, ASSOCIATED_RESET aresetn";
    attribute X_INTERFACE_INFO of aresetn      : signal is "xilinx.com:signal:reset:1.0 aresetn RST";
    attribute X_INTERFACE_PARAMETER of aresetn : signal is "POLARITY ACTIVE_LOW";
end entity eml_axi_bd;

architecture rtl of eml_axi_bd is
begin

    u_eml_axi : entity work.eml_axi
        generic map (G_DEPTH => G_DEPTH, G_NUM_VARS => G_NUM_VARS, G_PHASE => G_PHASE, G_FIFO_DEPTH => G_FIFO_DEPTH)
        port map (
            aclk => aclk, aresetn => aresetn,
            s_axi_awaddr => s_axi_awaddr, s_axi_awprot => s_axi_awprot, s_axi_awvalid => s_axi_awvalid,
            s_axi_awready => s_axi_awready, s_axi_wdata => s_axi_wdata, s_axi_wstrb => s_axi_wstrb,
            s_axi_wvalid => s_axi_wvalid, s_axi_wready => s_axi_wready, s_axi_bresp => s_axi_bresp,
            s_axi_bvalid => s_axi_bvalid, s_axi_bready => s_axi_bready, s_axi_araddr => s_axi_araddr,
            s_axi_arprot => s_axi_arprot, s_axi_arvalid => s_axi_arvalid, s_axi_arready => s_axi_arready,
            s_axi_rdata => s_axi_rdata, s_axi_rresp => s_axi_rresp, s_axi_rvalid => s_axi_rvalid,
            s_axi_rready => s_axi_rready,
            s_axis_tdata => s_axis_tdata, s_axis_tkeep => s_axis_tkeep, s_axis_tlast => s_axis_tlast,
            s_axis_tvalid => s_axis_tvalid, s_axis_tready => s_axis_tready,
            m_axis_tdata => m_axis_tdata, m_axis_tkeep => m_axis_tkeep, m_axis_tlast => m_axis_tlast,
            m_axis_tvalid => m_axis_tvalid, m_axis_tready => m_axis_tready);

end architecture rtl;
