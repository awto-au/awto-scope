// Heartbeat with the counter on PLL CLKOS2 (62.5 MHz), PLL config as probe_min: MISO bit 12, pin 3 bit 24 (awto-2000#257).
// Pin 32 (MISO pad -> MCU PA6): ~7.6 kHz while CS (pin 27) is low, tristate otherwise.
// Pin 3: ~1.9 Hz blink. Tristate drives T directly (no inverter), see probe_min.v.
`default_nettype none
module probe_hb_pll (
    input  wire        clk_in,      // pin 1, 25 MHz
    input  wire        spi_cs_n,    // pin 27
    inout  wire        spi_sck,     // pin 31
    inout  wire        spi_miso,    // pin 32
    inout  wire        spi_mosi,    // pin 49
    input  wire [7:0]  da,
    input  wire [7:0]  db,
    output wire        enca,
    output wire        encb,
    output wire        pwm_ch1,     // pin 3
    input  wire        pin2_in,
    output wire        fast_ch1,
    output wire        fast_ch2,
    output wire        afe1_ds, afe1_shcp, afe1_stcp,
    output wire        afe2_ds, afe2_shcp, afe2_stcp,
    output wire        awg_mute,
    output wire        dac_pd,
    output wire        dac_clk,
    output wire [11:0] dac_d
);
    assign enca = 1'b0;
    assign encb = 1'b0;
    assign fast_ch1 = 1'b0;
    assign fast_ch2 = 1'b0;
    assign afe1_ds = 1'b0;
    assign afe1_shcp = 1'b0;
    assign afe1_stcp = 1'b0;
    assign afe2_ds = 1'b0;
    assign afe2_shcp = 1'b0;
    assign afe2_stcp = 1'b0;
    assign awg_mute = 1'b0;
    assign dac_pd = 1'b1;
    assign dac_clk = 1'b0;
    assign dac_d = 12'h800;

    wire clk;
    wire pll_lock;
    wire [7:0] pllc_dato, pll_dati;
    wire pllc_clk, pllc_rst, pllc_stb, pllc_we, pll_ack;
    wire [4:0] pllc_adr;
    begin : g_pll
        wire clkop, clkos, clkos3, clkintfb;
        EHXPLLJ #(
            .CLKI_DIV(1), .CLKFB_DIV(10),
            .CLKOP_DIV(2), .CLKOS_DIV(4), .CLKOS2_DIV(8), .CLKOS3_DIV(2),
            .CLKOP_ENABLE("ENABLED"), .CLKOS_ENABLE("ENABLED"),
            .CLKOS2_ENABLE("ENABLED"), .CLKOS3_ENABLE("ENABLED"),
            .CLKOP_CPHASE(1), .CLKOS_CPHASE(3), .CLKOS2_CPHASE(7), .CLKOS3_CPHASE(1),
            .CLKOP_FPHASE(0), .CLKOS_FPHASE(0), .CLKOS2_FPHASE(0), .CLKOS3_FPHASE(0),
            .FEEDBK_PATH("INT_DIVD"), .PLL_USE_WB("ENABLED"), .STDBY_ENABLE("DISABLED"),
            .PLLRST_ENA("DISABLED"), .MRST_ENA("DISABLED"), .DPHASE_SOURCE("DISABLED"),
            .PLL_LOCK_MODE(0), .INTFB_WAKE("DISABLED")
        ) pll (
            .CLKI(clk_in), .CLKFB(clkintfb), .PHASESEL1(1'b0), .PHASESEL0(1'b0),
            .PHASEDIR(1'b0), .PHASESTEP(1'b0), .LOADREG(1'b0),
            .STDBY(1'b0), .PLLWAKESYNC(1'b0), .RST(1'b0), .RESETM(1'b0), .RESETC(1'b0),
            .RESETD(1'b0), .ENCLKOP(1'b1), .ENCLKOS(1'b1), .ENCLKOS2(1'b1), .ENCLKOS3(1'b1),
            .PLLCLK(pllc_clk), .PLLRST(pllc_rst), .PLLSTB(pllc_stb), .PLLWE(pllc_we),
            .PLLADDR4(pllc_adr[4]), .PLLADDR3(pllc_adr[3]), .PLLADDR2(pllc_adr[2]),
            .PLLADDR1(pllc_adr[1]), .PLLADDR0(pllc_adr[0]),
            .PLLDATI7(pllc_dato[7]), .PLLDATI6(pllc_dato[6]), .PLLDATI5(pllc_dato[5]), .PLLDATI4(pllc_dato[4]),
            .PLLDATI3(pllc_dato[3]), .PLLDATI2(pllc_dato[2]), .PLLDATI1(pllc_dato[1]), .PLLDATI0(pllc_dato[0]),
            .CLKOP(clkop), .CLKOS(clkos), .CLKOS2(clk), .CLKOS3(clkos3),
            .PLLDATO7(pll_dati[7]), .PLLDATO6(pll_dati[6]), .PLLDATO5(pll_dati[5]), .PLLDATO4(pll_dati[4]),
            .PLLDATO3(pll_dati[3]), .PLLDATO2(pll_dati[2]), .PLLDATO1(pll_dati[1]), .PLLDATO0(pll_dati[0]),
            .PLLACK(pll_ack),
            .LOCK(pll_lock), .INTLOCK(), .REFCLK(), .CLKINTFB(clkintfb)
        ) /* synthesis FREQUENCY_PIN_CLKI="25.000000" FREQUENCY_PIN_CLKOP="250.000000" FREQUENCY_PIN_CLKOS="125.000000" FREQUENCY_PIN_CLKOS2="62.500000" FREQUENCY_PIN_CLKOS3="250.000000" */;
    end


    reg [24:0] cnt = 25'd0;
    always @(posedge clk) cnt <= cnt + 25'd1;

    reg hb_fast = 1'b0, hb_slow = 1'b0;
    always @(posedge clk) begin
        hb_fast <= cnt[12];
        hb_slow <= cnt[24];
    end
    wire efb_ack;  // WBACKO stays 0 (bus idle); ORed in so synthesis keeps the EFB that binds the SPI pads
    assign pwm_ch1 = hb_slow | efb_ack;

    // EFB SPI is instantiated only to bind pads 31/32/49 (Diamond refuses LOCATE there); its WISHBONE bus is idle
    wire sck_i, miso_i, mosi_i;
    BB bb_sck  (.I(1'b0), .T(1'b1), .O(sck_i),  .B(spi_sck));
    BB bb_mosi (.I(1'b0), .T(1'b1), .O(mosi_i), .B(spi_mosi));
    // T high = tristate: released while CS is high
    BB bb_miso (.I(hb_fast), .T(spi_cs_n), .O(miso_i), .B(spi_miso));

    EFB #(
        .EFB_I2C1("DISABLED"), .EFB_I2C2("DISABLED"), .EFB_SPI("ENABLED"),
        .EFB_TC("DISABLED"), .EFB_UFM("DISABLED"),
        .EFB_WB_CLK_FREQ("62.5"), .DEV_DENSITY("1200L"),
        .SPI_MODE("SLAVE"), .SPI_LSB_FIRST("DISABLED"), .SPI_CLK_INV("DISABLED"),
        .SPI_PHASE_ADJ("DISABLED"), .SPI_SLAVE_HANDSHAKE("DISABLED"), .SPI_CLK_DIVIDER(1)
    ) efb (
        .WBCLKI(clk), .WBRSTI(1'b0), .WBCYCI(1'b0), .WBSTBI(1'b0), .WBWEI(1'b0),
        .WBACKO(efb_ack),
        .WBADRI7(1'b0), .WBADRI6(1'b0), .WBADRI5(1'b0), .WBADRI4(1'b0),
        .WBADRI3(1'b0), .WBADRI2(1'b0), .WBADRI1(1'b0), .WBADRI0(1'b0),
        .WBDATI7(1'b0), .WBDATI6(1'b0), .WBDATI5(1'b0), .WBDATI4(1'b0),
        .WBDATI3(1'b0), .WBDATI2(1'b0), .WBDATI1(1'b0), .WBDATI0(1'b0),
        .PLL0DATI7(pll_dati[7]), .PLL0DATI6(pll_dati[6]), .PLL0DATI5(pll_dati[5]), .PLL0DATI4(pll_dati[4]),
        .PLL0DATI3(pll_dati[3]), .PLL0DATI2(pll_dati[2]), .PLL0DATI1(pll_dati[1]), .PLL0DATI0(pll_dati[0]), .PLL0ACKI(pll_ack),
        .PLLCLKO(pllc_clk), .PLLRSTO(pllc_rst), .PLL0STBO(pllc_stb), .PLLWEO(pllc_we),
        .PLLADRO4(pllc_adr[4]), .PLLADRO3(pllc_adr[3]), .PLLADRO2(pllc_adr[2]), .PLLADRO1(pllc_adr[1]), .PLLADRO0(pllc_adr[0]),
        .PLLDATO7(pllc_dato[7]), .PLLDATO6(pllc_dato[6]), .PLLDATO5(pllc_dato[5]), .PLLDATO4(pllc_dato[4]),
        .PLLDATO3(pllc_dato[3]), .PLLDATO2(pllc_dato[2]), .PLLDATO1(pllc_dato[1]), .PLLDATO0(pllc_dato[0]),
        .PLL1DATI7(1'b0), .PLL1DATI6(1'b0), .PLL1DATI5(1'b0), .PLL1DATI4(1'b0),
        .PLL1DATI3(1'b0), .PLL1DATI2(1'b0), .PLL1DATI1(1'b0), .PLL1DATI0(1'b0), .PLL1ACKI(1'b0),
        .SPISCKI(sck_i), .SPIMISOI(miso_i), .SPIMOSII(mosi_i), .SPISCSN(spi_cs_n),
        .TCCLKI(1'b0), .TCRSTN(1'b1), .TCIC(1'b0), .UFMSN(1'b1)
    );
endmodule
`default_nettype wire
