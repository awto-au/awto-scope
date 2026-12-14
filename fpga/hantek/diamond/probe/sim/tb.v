`timescale 1ns/1ps
module tb;
  reg clk_in = 0; always #20 clk_in = ~clk_in;
  reg cs_n = 1;
  wire [7:0] dummy = 8'h00;
  wire pwm1, pwm2, enca, encb, f1, f2, a1d, a1s, a1t, a2d, a2s, a2t, mute, pd, dclk;
  wire [11:0] dd;
  probe_top dut (.clk_in(clk_in), .spi_cs_n(cs_n), .da(8'h5A), .db(8'hA5), .enca(enca), .encb(encb),
    .spi_sck(), .spi_miso(), .spi_mosi(), .pin2_in(1'b0), .pwm_ch1(pwm1), .fast_ch1(f1), .fast_ch2(f2),
    .afe1_ds(a1d), .afe1_shcp(a1s), .afe1_stcp(a1t), .afe2_ds(a2d), .afe2_shcp(a2s), .afe2_stcp(a2t),
    .awg_mute(mute), .dac_pd(pd), .dac_clk(dclk), .dac_d(dd));
  reg [7:0] m;
  integer i, bad = 0;
  task b(input [7:0] x); begin dut.efb.xfer(x, m); end endtask
  task chk(input [7:0] got, input [7:0] exp, input [255:0] what);
    begin if (got !== exp) begin bad = bad + 1; $display("FAIL %0s got %h exp %h", what, got, exp); end end
  endtask
  reg [7:0] rd [0:15];
  integer n;
  task readreg(input [7:0] r, input integer cnt);
    begin
      cs_n = 0; b(8'hA0); b(r);
      // dummy bytes until marker 00 (max 6)
      n = 0; m = 8'hFF;
      while (m !== 8'h00 && n < 6) begin b(8'hFF); n = n + 1; end
      for (i = 0; i < cnt; i = i + 1) begin b(8'hFF); rd[i] = m; end
      cs_n = 1; repeat (40) @(posedge dut.clk);
    end
  endtask
  initial begin
    wait (dut.pll_lock); repeat (200) @(posedge dut.clk);
    chk(dut.efb.cr1, 8'h80, "cr1 SPE"); chk(dut.efb.cr2, 8'h20, "cr2 SDBRE");
    readreg(8'h05, 8);
    chk(rd[0], "A", "id0"); chk(rd[1], "W", "id1"); chk(rd[2], "2", "id2"); chk(rd[6], 8'h01, "idver");
    cs_n = 0; b(8'hA8); b(8'h10); b(8'h12); b(8'h34); cs_n = 1; repeat (40) @(posedge dut.clk);
    readreg(8'h10, 2);
    chk(rd[0], 8'h12, "scratch0"); chk(rd[1], 8'h34, "scratch1");
    readreg(8'h14, 2);
    chk(rd[0], 8'h5A, "adc_a"); chk(rd[1], 8'hA5, "adc_b");
    cs_n = 0; b(8'hA8); b(8'h0A); b(8'h00); b(8'h40); cs_n = 1; repeat (40) @(posedge dut.clk);
    readreg(8'h20, 2);
    chk(rd[0], 8'h00, "pwm1lo"); chk(rd[1], 8'h40, "pwm1hi");
    readreg(8'h22, 2);
    chk(rd[0], 8'h00, "pwm2lo"); chk(rd[1], 8'h80, "pwm2hi");
    if (bad == 0) $display("PASS"); else $display("FAILED %0d", bad);
    $finish;
  end
  initial begin #200000; $display("TIMEOUT"); $finish; end
endmodule
