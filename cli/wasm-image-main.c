// This file is a part of Julia. License is MIT: https://julialang.org/license

// The `main` of a WASI command whose image defines its program as the C-callable
// function `julia_app_main`, which takes the command's arguments as `main` does and
// returns its exit status. The runtime and the image are linked into the module.

int jl_wasi_image_entrypoint(int argc, char *argv[], int (*entry)(int, char *[]));
int julia_app_main(int argc, char *argv[]);

int main(int argc, char *argv[])
{
    return jl_wasi_image_entrypoint(argc, argv, julia_app_main);
}
