# Diamond 3.14 headless aw2 build: diamondc build.tcl  (driver: scripts/run_aw2_diamond_build.py)
# Env: AW2_OUT (work dir; holds aw2_gateware.v + aw2_pins.lpf from the driver), AW2_BUS_FROM_PLL (0/1)
set here   [file normalize [file dirname [info script]]]
set outdir $::env(AW2_OUT)
file delete -force $outdir/impl $outdir/aw2.ldf $outdir/aw2.sty
cd $outdir

prj_project new -name aw2 -impl impl -dev LCMXO2-1200HC-4TG100C -synthesis [expr {[info exists ::env(AW2_SYNTHESIS)] ? $::env(AW2_SYNTHESIS) : "lse"}]
set topsrc [expr {[info exists ::env(AW2_TOP_V)] ? $::env(AW2_TOP_V) : "$here/aw2_top.v"}]
set fh [open $topsrc r]; set text [read $fh]; close $fh
if {[info exists ::env(AW2_BUS_FROM_PLL)]} {
    regsub {parameter BUS_FROM_PLL = [01]} $text "parameter BUS_FROM_PLL = $::env(AW2_BUS_FROM_PLL)" text
}
set fh [open $outdir/aw2_top.v w]; puts -nonewline $fh $text; close $fh
prj_src add $outdir/aw2_top.v
prj_src add $here/spi_frontend_efb.v
prj_src add $outdir/aw2_gateware.v
file copy -force $outdir/aw2_pins.lpf $outdir/aw2.lpf   ;# default Logic Preference file
prj_impl option top aw2_top
# PAR: timing-driven placement; cost table (seed) overridable via AW2_PAR_COST
prj_strgy set_value -strategy Strategy1 PROP_PAR_parPathBased=On
if {[info exists ::env(AW2_PAR_COST)]} {
    prj_strgy set_value -strategy Strategy1 PROP_PAR_PlcStCostTblParDes=$::env(AW2_PAR_COST)
}
# Synthesis/map options: AW2_SYN_OPTS="PROP_X=v,PROP_Y=w" (strategy properties); AW2_STOP=map|par stops early
if {[info exists ::env(AW2_SYN_OPTS)]} {
    foreach kv [split $::env(AW2_SYN_OPTS) ","] {
        if {$kv ne ""} { prj_strgy set_value -strategy Strategy1 $kv }
    }
}
prj_project save

prj_run Synthesis -impl impl -forceAll
prj_run Translate -impl impl -forceAll
prj_run Map       -impl impl -forceAll
if {[info exists ::env(AW2_STOP)] && $::env(AW2_STOP) eq "map"} { prj_project close; exit }
prj_run PAR       -impl impl -forceAll
if {[info exists ::env(AW2_STOP)] && $::env(AW2_STOP) eq "par"} { prj_project close; exit }
prj_run Export    -impl impl -forceAll -task Bitgen
prj_project close

exit
