# Diamond 3.14 headless CAN decoder build: diamondc build.tcl  (driver: scripts/run_can_diamond_build.py)
# Env: CAN_OUT (work dir; holds can_gateware.v + aw2_pins.lpf from the driver), CAN_BUS_FROM_PLL (0/1)
set here   [file normalize [file dirname [info script]]]
set outdir $::env(CAN_OUT)
file delete -force $outdir/impl $outdir/can.ldf $outdir/can.sty
cd $outdir

prj_project new -name can -impl impl -dev LCMXO2-1200HC-4TG100C -synthesis [expr {[info exists ::env(CAN_SYNTHESIS)] ? $::env(CAN_SYNTHESIS) : "lse"}]
set fh [open $here/can_top.v r]; set text [read $fh]; close $fh
if {[info exists ::env(CAN_BUS_FROM_PLL)]} {
    regsub {parameter BUS_FROM_PLL = [01]} $text "parameter BUS_FROM_PLL = $::env(CAN_BUS_FROM_PLL)" text
}
set fh [open $outdir/can_top.v w]; puts -nonewline $fh $text; close $fh
prj_src add $outdir/can_top.v
prj_src add $here/../aw2/spi_frontend_efb.v
prj_src add $outdir/can_gateware.v
file copy -force $outdir/aw2_pins.lpf $outdir/can.lpf   ;# default Logic Preference file
prj_impl option top can_top
# PAR: timing-driven placement; cost table (seed) overridable via CAN_PAR_COST
prj_strgy set_value -strategy Strategy1 PROP_PAR_parPathBased=On
if {[info exists ::env(CAN_PAR_COST)]} {
    prj_strgy set_value -strategy Strategy1 PROP_PAR_PlcStCostTblParDes=$::env(CAN_PAR_COST)
}
# Synthesis/map options: CAN_SYN_OPTS="PROP_X=v,PROP_Y=w" (strategy properties); CAN_STOP=map|par stops early
if {[info exists ::env(CAN_SYN_OPTS)]} {
    foreach kv [split $::env(CAN_SYN_OPTS) ","] {
        if {$kv ne ""} { prj_strgy set_value -strategy Strategy1 $kv }
    }
}
prj_project save

prj_run Synthesis -impl impl -forceAll
prj_run Translate -impl impl -forceAll
prj_run Map       -impl impl -forceAll
if {[info exists ::env(CAN_STOP)] && $::env(CAN_STOP) eq "map"} { prj_project close; exit }
prj_run PAR       -impl impl -forceAll
if {[info exists ::env(CAN_STOP)] && $::env(CAN_STOP) eq "par"} { prj_project close; exit }
prj_run Export    -impl impl -forceAll -task Bitgen
prj_project close

exit
