/* SYST:ERR? text for the codes the app pushes that the reduced library list lacks (USE_FULL_ERROR_LIST=0).
 * Pulled in with -include (app/CMakeLists.txt) so error.c sees it. Names differ from the library's to
 * avoid clashing with the SCPI_ERROR_* fallback macros in scpi_*.h. */
#ifndef A2K_SCPI_ERRORS_H
#define A2K_SCPI_ERRORS_H

#define LIST_OF_USER_ERRORS \
	X(A2K_ERR_HEADER_SUFFIX_RANGE, -114, "Header suffix out of range") \
	X(A2K_ERR_SETTINGS_CONFLICT,   -221, "Settings conflict") \
	X(A2K_ERR_DATA_OUT_OF_RANGE,   -222, "Data out of range") \
	X(A2K_ERR_DATA_CORRUPT,        -230, "Data corrupt or stale") \
	X(A2K_ERR_ARB_UPLOAD,          -300, "Arb not loaded: upload from PC") \
	X(A2K_ERR_HARDWARE_ERROR,      -240, "Hardware error") \
	X(A2K_ERR_HARDWARE_MISSING,    -241, "Hardware missing")

#endif
