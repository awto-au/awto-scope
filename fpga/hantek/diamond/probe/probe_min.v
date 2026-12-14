// Discriminator for the EFB user-SPI slave (awto-2000#257): no PLL, no register file, tiny WISHBONE sequencer.
// MODE 0: CR1/CR2 setup, one TXDR write of A5, then nothing.  MODE 1: TXDR fed from a counter on TRDY.
// MODE 2: RXDR echoed into TXDR.  Pin 3 = heartbeat (idle low until the first WISHBONE ack).
`default_nettype none

module probe_min (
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
    localparam MODE = 1;
    localparam CLKSEL = 1;  // 0: pin 1 direct (25 MHz), 1: PLL CLKOS2 (62.5 MHz) as in V07 (WBCLKI = PLL CLKOS2)
    localparam CSRST = 1;   // engine held in reset while CS is high, as V07 (CS = LSR of the WB engine FFs)
    localparam CRINIT = 0;  // 0: no CR1/CR2 writes (V07 relies on the 0x72 preload), 1: write CR1/CR2 first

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
        assign pll_lock = 1'b0;
    end endgenerate

    reg [3:0] por = 4'd0;
    always @(posedge clk) if (!por[3]) por <= por + 4'd1;
    wire rst = (CSRST ? spi_cs_n : ~por[3]);

    // SPI core register addresses (TN-02163 table 9.1)
    localparam [7:0] A_CR1 = 8'h55, A_CR2 = 8'h56, A_TXDR = 8'h59, A_SR = 8'h5A, A_RXDR = 8'h5B;

    // ---- WISHBONE master ----
    reg        wb_cyc, wb_we, go, go_we;
    reg  [7:0] wb_adr, wb_dato, wb_rdat, go_adr, go_dat;
    wire [7:0] wb_dati;
    wire       wb_ack;
    reg  [1:0] bs;
    wire       done = (bs == 2'd2);
    wire       idle = (bs == 2'd0) && !go;
    reg        ack_seen;

    always @(posedge clk) begin
        if (rst) begin
            bs <= 2'd0; wb_cyc <= 1'b0; wb_we <= 1'b0; ack_seen <= 1'b0;
        end else case (bs)
            2'd0: if (go) begin
                      wb_cyc <= 1'b1; wb_we <= go_we; wb_adr <= go_adr; wb_dato <= go_dat; bs <= 2'd1;
                  end
            2'd1: if (wb_ack) begin
                      wb_cyc <= 1'b0; wb_we <= 1'b0; wb_rdat <= wb_dati; ack_seen <= 1'b1; bs <= 2'd2;
                  end
            default: bs <= 2'd0;
        endcase
    end

    // ---- sequencer ----
    reg [3:0] st;
    reg [7:0] cnt, last;
    reg       trdy_seen;

    always @(posedge clk) begin
        go <= 1'b0;
        if (rst) begin
            st <= 4'd0; cnt <= 8'h40; last <= 8'h3C; trdy_seen <= 1'b0;
        end else case (st)
            4'd0: if (!CRINIT) st <= 4'd4;
                  else if (idle) begin go <= 1'b1; go_we <= 1'b1; go_adr <= A_CR1; go_dat <= 8'h80; st <= 4'd1; end
            4'd1: if (done) st <= 4'd2;
            4'd2: if (idle) begin go <= 1'b1; go_we <= 1'b1; go_adr <= A_CR2; go_dat <= 8'h00; st <= 4'd3; end
            4'd3: if (done) st <= 4'd4;
            4'd4: if (idle) begin
                if (MODE == 0) begin
                    go <= 1'b1; go_we <= 1'b1; go_adr <= A_TXDR; go_dat <= 8'hA5; st <= 4'd5;
                end else begin
                    go <= 1'b1; go_we <= 1'b0; go_adr <= A_SR; go_dat <= 8'h00; st <= 4'd6;
                end
            end
            4'd5: if (done) st <= 4'd5;
            4'd6: if (done) begin
                if (wb_rdat[4]) trdy_seen <= 1'b1;
                st <= 4'd4;
                if (MODE == 2 && wb_rdat[3]) begin
                    go <= 1'b1; go_we <= 1'b0; go_adr <= A_RXDR; go_dat <= 8'h00; st <= 4'd8;
                end else if (wb_rdat[4]) begin
                    go <= 1'b1; go_we <= 1'b1; go_adr <= A_TXDR;
                    go_dat <= (MODE == 1) ? cnt : last;
                    if (MODE == 1) cnt <= (cnt == 8'h7F) ? 8'h40 : cnt + 8'd1;
                    st <= 4'd7;
                end
            end
            4'd7: if (done) st <= 4'd4;
            4'd8: if (done) begin last <= wb_rdat; st <= 4'd4; end
            default: st <= 4'd0;
        endcase
    end

    // pin 3: low until first WB ack; 3.05 kHz after; 24.4 kHz once TRDY has been read as 1
    reg [15:0] hb;
    always @(posedge clk_in) hb <= hb + 16'd1;
    assign pwm_ch1 = ack_seen & (trdy_seen ? hb[9] : hb[12]);

    // ---- user SPI pads (EFB ports hard-wired to pins 31/32/49) ----
    wire sck_i, sck_o, sck_en, miso_i, miso_o, miso_en, mosi_i, mosi_o, mosi_en;
    // SPI*EN drives T directly (tristate polarity); an inverter here sets TSMUX=INV in the pad tile, V07 has none
    BB bb_sck  (.I(sck_o),  .T(sck_en),  .O(sck_i),  .B(spi_sck));
    BB bb_miso (.I(miso_o), .T(miso_en), .O(miso_i), .B(spi_miso));
    BB bb_mosi (.I(mosi_o), .T(mosi_en), .O(mosi_i), .B(spi_mosi));

    EFB #(
        .EFB_I2C1("DISABLED"), .EFB_I2C2("DISABLED"), .EFB_SPI("ENABLED"),
        .EFB_TC("DISABLED"), .EFB_UFM("DISABLED"),
        .EFB_WB_CLK_FREQ(CLKSEL ? "62.5" : "25"), .DEV_DENSITY("1200L"),
        .SPI_MODE("SLAVE"), .SPI_LSB_FIRST("DISABLED"), .SPI_CLK_INV("DISABLED"),
        .SPI_PHASE_ADJ("DISABLED"), .SPI_SLAVE_HANDSHAKE("DISABLED"), .SPI_CLK_DIVIDER(1)
    ) efb (
        .WBCLKI(clk), .WBRSTI(1'b0), .WBCYCI(wb_cyc), .WBSTBI(wb_cyc), .WBWEI(wb_we),
        .WBADRI7(wb_adr[7]), .WBADRI6(wb_adr[6]), .WBADRI5(wb_adr[5]), .WBADRI4(wb_adr[4]),
        .WBADRI3(wb_adr[3]), .WBADRI2(wb_adr[2]), .WBADRI1(wb_adr[1]), .WBADRI0(wb_adr[0]),
        .WBDATI7(wb_dato[7]), .WBDATI6(wb_dato[6]), .WBDATI5(wb_dato[5]), .WBDATI4(wb_dato[4]),
        .WBDATI3(wb_dato[3]), .WBDATI2(wb_dato[2]), .WBDATI1(wb_dato[1]), .WBDATI0(wb_dato[0]),
        .WBDATO7(wb_dati[7]), .WBDATO6(wb_dati[6]), .WBDATO5(wb_dati[5]), .WBDATO4(wb_dati[4]),
        .WBDATO3(wb_dati[3]), .WBDATO2(wb_dati[2]), .WBDATO1(wb_dati[1]), .WBDATO0(wb_dati[0]),
        .WBACKO(wb_ack),
        .PLL0DATI7(pll_dati[7]), .PLL0DATI6(pll_dati[6]), .PLL0DATI5(pll_dati[5]), .PLL0DATI4(pll_dati[4]),
        .PLL0DATI3(pll_dati[3]), .PLL0DATI2(pll_dati[2]), .PLL0DATI1(pll_dati[1]), .PLL0DATI0(pll_dati[0]), .PLL0ACKI(pll_ack),
        .PLLCLKO(pllc_clk), .PLLRSTO(pllc_rst), .PLL0STBO(pllc_stb), .PLLWEO(pllc_we),
        .PLLADRO4(pllc_adr[4]), .PLLADRO3(pllc_adr[3]), .PLLADRO2(pllc_adr[2]), .PLLADRO1(pllc_adr[1]), .PLLADRO0(pllc_adr[0]),
        .PLLDATO7(pllc_dato[7]), .PLLDATO6(pllc_dato[6]), .PLLDATO5(pllc_dato[5]), .PLLDATO4(pllc_dato[4]),
        .PLLDATO3(pllc_dato[3]), .PLLDATO2(pllc_dato[2]), .PLLDATO1(pllc_dato[1]), .PLLDATO0(pllc_dato[0]),
        .PLL1DATI7(1'b0), .PLL1DATI6(1'b0), .PLL1DATI5(1'b0), .PLL1DATI4(1'b0),
        .PLL1DATI3(1'b0), .PLL1DATI2(1'b0), .PLL1DATI1(1'b0), .PLL1DATI0(1'b0), .PLL1ACKI(1'b0),
        .SPISCKI(sck_i), .SPIMISOI(miso_i), .SPIMOSII(mosi_i), .SPISCSN(spi_cs_n),
        .SPISCKO(sck_o), .SPISCKEN(sck_en), .SPIMISOO(miso_o), .SPIMISOEN(miso_en),
        .SPIMOSIO(mosi_o), .SPIMOSIEN(mosi_en),
        .TCCLKI(1'b0), .TCRSTN(1'b1), .TCIC(1'b0), .UFMSN(1'b1)
    );
endmodule
`default_nettype wire
