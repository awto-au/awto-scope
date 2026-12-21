// Behavioural stand-ins for the Diamond primitives, simulation only.
module EHXPLLJ #(parameter CLKI_DIV=1, CLKFB_DIV=1, CLKOP_DIV=8, CLKOS_DIV=8, CLKOS2_DIV=8, CLKOS3_DIV=8,
    CLKOP_ENABLE="", CLKOS_ENABLE="", CLKOS2_ENABLE="", CLKOS3_ENABLE="",
    CLKOP_CPHASE=0, CLKOS_CPHASE=0, CLKOS2_CPHASE=0, CLKOS3_CPHASE=0,
    CLKOP_FPHASE=0, CLKOS_FPHASE=0, CLKOS2_FPHASE=0, CLKOS3_FPHASE=0,
    FEEDBK_PATH="", PLL_USE_WB="", STDBY_ENABLE="", PLLRST_ENA="", MRST_ENA="", DPHASE_SOURCE="",
    PLL_LOCK_MODE=0, INTFB_WAKE="")
  (input CLKI, CLKFB, PHASESEL1, PHASESEL0, PHASEDIR, PHASESTEP, LOADREG, STDBY, PLLWAKESYNC, RST,
   RESETM, RESETC, RESETD, ENCLKOP, ENCLKOS, ENCLKOS2, ENCLKOS3, PLLCLK, PLLRST, PLLSTB, PLLWE,
   PLLDATI7, PLLDATI6, PLLDATI5, PLLDATI4, PLLDATI3, PLLDATI2, PLLDATI1, PLLDATI0,
   PLLADDR4, PLLADDR3, PLLADDR2, PLLADDR1, PLLADDR0,
   output PLLDATO7, PLLDATO6, PLLDATO5, PLLDATO4, PLLDATO3, PLLDATO2, PLLDATO1, PLLDATO0, PLLACK,
   output CLKOP, CLKOS, CLKOS2, CLKOS3, LOCK, INTLOCK, REFCLK, CLKINTFB);
  assign {PLLDATO7, PLLDATO6, PLLDATO5, PLLDATO4, PLLDATO3, PLLDATO2, PLLDATO1, PLLDATO0, PLLACK} = 9'b0;
  reg c = 0; reg lock = 0;
  always #8 c = ~c;
  assign CLKOS2 = c; assign CLKOS = c; assign CLKOP = c; assign CLKOS3 = 0;
  initial begin #200 lock = 1; end
  assign LOCK = lock;
endmodule
module ODDRXE (input D0, D1, SCLK, RST, output Q); assign Q = SCLK ? D0 : D1; endmodule

// EFB SPI slave model: WISHBONE regs + byte-level SPI core driven by the testbench.
module EFB #(parameter EFB_I2C1="", EFB_I2C2="", EFB_SPI="", EFB_TC="", EFB_UFM="", EFB_WB_CLK_FREQ="",
    DEV_DENSITY="", SPI_MODE="", SPI_LSB_FIRST="", SPI_CLK_INV="", SPI_PHASE_ADJ="",
    SPI_SLAVE_HANDSHAKE="", SPI_CLK_DIVIDER=1)
  (input WBCLKI, WBRSTI, WBCYCI, WBSTBI, WBWEI,
   input WBADRI7, WBADRI6, WBADRI5, WBADRI4, WBADRI3, WBADRI2, WBADRI1, WBADRI0,
   input WBDATI7, WBDATI6, WBDATI5, WBDATI4, WBDATI3, WBDATI2, WBDATI1, WBDATI0,
   input PLL0DATI7, PLL0DATI6, PLL0DATI5, PLL0DATI4, PLL0DATI3, PLL0DATI2, PLL0DATI1, PLL0DATI0, PLL0ACKI,
   input PLL1DATI7, PLL1DATI6, PLL1DATI5, PLL1DATI4, PLL1DATI3, PLL1DATI2, PLL1DATI1, PLL1DATI0, PLL1ACKI,
   input SPISCKI, SPIMISOI, SPIMOSII, SPISCSN, TCCLKI, TCRSTN, TCIC, UFMSN,
   output WBDATO7, WBDATO6, WBDATO5, WBDATO4, WBDATO3, WBDATO2, WBDATO1, WBDATO0, WBACKO,
   output PLLCLKO, PLLRSTO, PLL0STBO, PLLWEO, PLLADRO4, PLLADRO3, PLLADRO2, PLLADRO1, PLLADRO0,
   output PLLDATO7, PLLDATO6, PLLDATO5, PLLDATO4, PLLDATO3, PLLDATO2, PLLDATO1, PLLDATO0,
   output SPISCKO, SPISCKEN, SPIMISOO, SPIMISOEN, SPIMOSIO, SPIMOSIEN);
  assign {PLLCLKO, PLLRSTO, PLL0STBO, PLLWEO, PLLADRO4, PLLADRO3, PLLADRO2, PLLADRO1, PLLADRO0} = 9'b0;
  assign {PLLDATO7, PLLDATO6, PLLDATO5, PLLDATO4, PLLDATO3, PLLDATO2, PLLDATO1, PLLDATO0} = 8'b0;
  assign {SPISCKO, SPISCKEN, SPIMISOO, SPIMISOEN, SPIMOSIO, SPIMOSIEN} = 6'b0;
  wire [7:0] adr = {WBADRI7,WBADRI6,WBADRI5,WBADRI4,WBADRI3,WBADRI2,WBADRI1,WBADRI0};
  wire [7:0] dat = {WBDATI7,WBDATI6,WBDATI5,WBDATI4,WBDATI3,WBDATI2,WBDATI1,WBDATI0};
  reg  [7:0] dato; reg ack = 0;
  assign {WBDATO7,WBDATO6,WBDATO5,WBDATO4,WBDATO3,WBDATO2,WBDATO1,WBDATO0} = dato;
  assign WBACKO = ack;
  reg [7:0] cr1 = 0, cr2 = 0, txdr = 0, rxdr = 0;
  reg tx_full = 0, rrdy = 0, marker = 0;
  integer errors = 0;
  always @(posedge WBCLKI) begin
    ack <= 0;
    if (WBCYCI && WBSTBI && !ack) begin
      ack <= 1;
      if (WBWEI) case (adr)
        8'h55: cr1 <= dat;
        8'h56: begin cr2 <= dat; tx_full <= 0; marker <= 0; rrdy <= 0; end
        8'h59: begin txdr <= dat; tx_full <= 1; end
        default: ;
      endcase else case (adr)
        8'h5A: dato <= {3'b0, !tx_full, rrdy, 3'b0};
        8'h5B: begin dato <= rxdr; rrdy <= 0; end
        default: dato <= 8'hxx;
      endcase
    end
  end
  // testbench byte transfer: one byte time = 28 WB clocks
  task xfer(input [7:0] mosi, output [7:0] miso);
    begin
      if (tx_full && !marker) begin miso = 8'h00; marker = 1; end
      else if (tx_full)       begin miso = txdr;  tx_full = 0; end
      else                    miso = 8'hFF;
      repeat (28) @(posedge WBCLKI);
      rxdr = mosi; rrdy = 1;
    end
  endtask
endmodule

module BB (input I, T, output O, inout B); assign B = T ? 1'bz : I; assign O = B; endmodule

// pmi_ram_dp, regmode "reg": address register then output register (Q 2 read clocks after RdAddress)
module pmi_ram_dp #(parameter pmi_wr_addr_depth=512, pmi_wr_addr_width=9, pmi_wr_data_width=18,
                    pmi_rd_addr_depth=512, pmi_rd_addr_width=9, pmi_rd_data_width=18, pmi_regmode="reg", pmi_gsr="disable",
                    pmi_resetmode="sync", pmi_optimization="speed", pmi_init_file="none", pmi_init_file_format="binary",
                    pmi_family="EC", module_type="pmi_ram_dp")
  (input [pmi_wr_data_width-1:0] Data, input [pmi_wr_addr_width-1:0] WrAddress, input [pmi_rd_addr_width-1:0] RdAddress,
   input WrClock, RdClock, WrClockEn, RdClockEn, WE, Reset, output reg [pmi_rd_data_width-1:0] Q);
  reg [pmi_wr_data_width-1:0] mem [0:pmi_wr_addr_depth-1];
  reg [pmi_rd_addr_width-1:0] a;
  initial $readmemh(pmi_init_file, mem);
  always @(posedge WrClock) if (WrClockEn && WE) mem[WrAddress] <= Data;
  always @(posedge RdClock) if (RdClockEn) begin a <= RdAddress; Q <= mem[a]; end
endmodule
