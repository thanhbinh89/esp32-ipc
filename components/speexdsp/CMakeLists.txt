idf_component_register(SRCS "mdf.c" "preprocess.c" "fftwrap.c" "filterbank.c" "kiss_fft.c" "kiss_fftr.c"
                       INCLUDE_DIRS ".")

# Runs a hundred times a second, while the project is compiled for debugging (-Og).
# -fno-math-errno lets the compiler use the FPU's square root.
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -fno-math-errno -fsingle-precision-constant -DHAVE_CONFIG_H)
