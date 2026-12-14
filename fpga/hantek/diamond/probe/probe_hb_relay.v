// Audible alive image (awto-2000#135): every frame shifts one byte into both AFE 74HC595 chains and latches on the shared STCP.
// Frame = relay-coil pattern (0x1F, coil bits set) then the safe pattern (0xE0) ~40 ms later; MISO/pin 3 heartbeats as probe_hb.
// CLKSEL 0: pin 1 direct fabric clock, 1: PLL CLKOS2 62.5 MHz (as probe_min).
`default_nettype none
module probe_hb_relay (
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
    assign awg_mute = 1'b0;
    assign dac_pd = 1'b1;
    assign dac_clk = 1'b0;
    assign dac_d = 12'h800;

    localparam CLKSEL = 1;
    wire clk;
    wire pll_lock;
    wire [7:0] pllc_dato, pll_dati;
    wire pllc_clk, pllc_rst, pllc_stb, pllc_we, pll_ack;
    wire [4:0] pllc_adr;
    generate if (CLKSEL == 1) begin : g_pll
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
    end else begin : g_nopll
        assign clk = clk_in;
        assign pll_dati = 8'h00;
        assign pll_ack = 1'b0;
    end endgenerate

    // free-running heartbeat counter: MISO bit 12 (7.6 kHz at 62.5 MHz, 3.1 kHz at 25 MHz), pin 3 bit 24
    reg [24:0] hbc = 25'd0;
    always @(posedge clk) hbc <= hbc + 25'd1;
    reg hb_fast = 1'b0, hb_slow = 1'b0;
    always @(posedge clk) begin
        hb_fast <= hbc[12];
        hb_slow <= hbc[24];
    end
    wire efb_ack;  // WBACKO stays 0 (bus idle); ORed in so synthesis keeps the EFB that binds the SPI pads
    assign pwm_ch1 = hb_slow | efb_ack;

    // frame timer: 2^25 clk at 62.5 MHz (0.54 s), 2^24 at 25 MHz (0.67 s); second write ~2^(W-4) clk later (coil pulse)
    localparam W = CLKSEL ? 25 : 24;
    reg [W-1:0] fr = {W{1'b0}};
    always @(posedge clk) fr <= fr + 1'b1;
    wire trig_a = (fr == {W{1'b0}});
    wire trig_b = (fr == ({{(W-1){1'b0}}, 1'b1} << (W - 4)));

    // shifter: one step = 64 clk (1.0 us at 62.5 MHz, 2.6 us at 25 MHz); SHCP high and low each last one step
    reg [5:0] dv = 6'd0;
    always @(posedge clk) dv <= dv + 6'd1;
    wire step = (dv == 6'd0);
    reg [4:0] sc = 5'd18;   // 18 = idle
    reg [7:0] sh = 8'd0;
    reg ds = 1'b0, shcp = 1'b0, stcp = 1'b0;
    always @(posedge clk) begin
        if (trig_a || trig_b) begin
            sh <= trig_a ? 8'h1F : 8'hE0;
            sc <= 5'd0;
        end else if (step && sc != 5'd18) begin
            sc <= sc + 5'd1;
            if (sc < 5'd16) begin
                if (!sc[0]) begin ds <= sh[7]; shcp <= 1'b0; end   // even: present bit, SHCP low
                else begin shcp <= 1'b1; sh <= {sh[6:0], 1'b0}; end // odd: SHCP rising edge
            end else if (sc == 5'd16) begin shcp <= 1'b0; stcp <= 1'b1; end
            else stcp <= 1'b0;
        end
    end
    assign afe1_ds = ds;   assign afe2_ds = ds;
    assign afe1_shcp = shcp; assign afe2_shcp = shcp;
    assign afe1_stcp = stcp; assign afe2_stcp = stcp;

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
