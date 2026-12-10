# This file is a part of Julia. License is MIT: https://julialang.org/license

# The REPL's keystroke path, run by a WASI image's library stage after the REPL is loaded, so
# that the stage's collector compiles what it calls (held_specializations in held.jl).
#
# The REPL's own precompile workload drives a REPL session on a pseudo-terminal, which a WASI
# guest cannot open. This runs the editing calls the REPL's key map makes for typed input, with
# input highlighting on, on a LineEditREPL over a TTYTerminal whose streams are buffers: the same
# terminal, state and prompt types as an interactive session, so the same specializations. It
# defines nothing outside its own anonymous module.
let m = Module()
    Core.eval(m, quote
        const REPL = Base.require(Base.PkgId(Base.UUID("3fa0cd96-eef1-5676-8a61-b3b8758bbffb"), "REPL"))
        const LE = REPL.LineEdit
        function workload()
            out = IOContext(IOBuffer(), :color => true)
            term = REPL.Terminals.TTYTerminal(get(ENV, "TERM", "xterm"), IOBuffer(), out, IOBuffer())
            repl = REPL.LineEditREPL(term, true)
            repl.options = REPL.Options(confirm_exit = false)
            repl.specialdisplay = REPL.REPLDisplay(repl)
            iface = REPL.setup_interface(repl)
            s = LE.init_state(term, iface)
            LE.activate(LE.mode(s), s, term, term)
            for line in ("R = Base.REPL_MODULE_REF[]; x = map(string, 1:3)  # a comment",
                         "f(x::Int) = (y = x^2 + 0x1f; \"v=\$y\")",
                         "@time sum(rand(3)) .+ [1.5, 2e3] |> println",
                         "for i in 1:2; println(:sym, 'c', i); end",
                         "using Base: Iterators")
                for c in line
                    LE.edit_insert(s, string(c))
                end
                LE.edit_move_left(s)
                LE.edit_backspace(s)
                LE.edit_clear(s)
            end
            return nothing
        end
    end)
    Base.invokelatest(Core.eval(m, :workload))
end
