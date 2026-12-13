# This file is a part of Julia. License is MIT: https://julialang.org/license

using Test, Libdl, libLLVM_jll

function check_cmpxchg(handle, ctx)
    mod = @ccall "libLLVM".LLVMModuleCreateWithNameInContext("test"::Cstring, ctx::Ptr{Cvoid})::Ptr{Cvoid}
    builder = @ccall "libLLVM".LLVMCreateBuilderInContext(ctx::Ptr{Cvoid})::Ptr{Cvoid}
    try
        void = @ccall "libLLVM".LLVMVoidTypeInContext(ctx::Ptr{Cvoid})::Ptr{Cvoid}
        ft = @ccall "libLLVM".LLVMFunctionType(void::Ptr{Cvoid}, C_NULL::Ptr{Ptr{Cvoid}}, 0::Cuint, 0::Cint)::Ptr{Cvoid}
        fn = @ccall "libLLVM".LLVMAddFunction(mod::Ptr{Cvoid}, "f"::Cstring, ft::Ptr{Cvoid})::Ptr{Cvoid}
        bb = @ccall "libLLVM".LLVMAppendBasicBlockInContext(ctx::Ptr{Cvoid}, fn::Ptr{Cvoid}, "entry"::Cstring)::Ptr{Cvoid}
        @ccall "libLLVM".LLVMPositionBuilderAtEnd(builder::Ptr{Cvoid}, bb::Ptr{Cvoid})::Cvoid
        ty = @ccall "libLLVM".LLVMInt32TypeInContext(ctx::Ptr{Cvoid})::Ptr{Cvoid}
        ptr = @ccall "libLLVM".LLVMBuildAlloca(builder::Ptr{Cvoid}, ty::Ptr{Cvoid}, "x"::Cstring)::Ptr{Cvoid}
        val = @ccall "libLLVM".LLVMConstNull(ty::Ptr{Cvoid})::Ptr{Cvoid}
        cmpxchg = dlsym(handle, :LLVMBuildAtomicCmpXchgSyncScope)
        monotonic = 2
        inst = @ccall $cmpxchg(builder::Ptr{Cvoid}, ptr::Ptr{Cvoid}, val::Ptr{Cvoid}, val::Ptr{Cvoid},
                               monotonic::Cint, monotonic::Cint, 0::Cuint)::Ptr{Cvoid}
        @test inst != C_NULL
        @ccall "libLLVM".LLVMBuildRetVoid(builder::Ptr{Cvoid})::Ptr{Cvoid}
        status = @ccall "libLLVM".LLVMVerifyModule(mod::Ptr{Cvoid}, 2::Cint, C_NULL::Ptr{Cstring})::Cint
        @test status == 0
    finally
        @ccall "libLLVM".LLVMDisposeBuilder(builder::Ptr{Cvoid})::Cvoid
        @ccall "libLLVM".LLVMDisposeModule(mod::Ptr{Cvoid})::Cvoid
    end
end

base_call(x::Int32) = Base.llvmcall("ret i32 %0", Int32, Tuple{Int32}, x)
core_call(x::Int32) = Core.Intrinsics.llvmcall("ret i32 %0", Int32, Tuple{Int32}, x)

@testset "Linked LLVM" begin
    compiler = ccall(:jl_get_LLVM_VERSION, UInt32, ()) != 0
    @test libLLVM_jll.is_available() == compiler
    @test (Base.libllvm_path() !== nothing) == compiler
    handle = dlopen("libLLVM"; throw_error=false)
    if compiler
        @test base_call(Int32(17)) == 17
        @test core_call(Int32(23)) == 23
        @test handle == dlopen(String(Base.libllvm_path()))
        create = dlsym(handle, :LLVMContextCreate)
        ctx = ccall(create, Ptr{Cvoid}, ())
        @test ctx != C_NULL
        try
            check_cmpxchg(handle, ctx)
            ty = ccall((:LLVMIntTypeInContext, "libLLVM"), Ptr{Cvoid}, (Ptr{Cvoid}, Cuint), ctx, 37)
            @test ccall((:LLVMGetIntTypeWidth, "libLLVM"), Cuint, (Ptr{Cvoid},), ty) == 37
        finally
            ccall((:LLVMContextDispose, "libLLVM"), Cvoid, (Ptr{Cvoid},), ctx)
        end
    else
        @test handle === nothing
    end
end

@noinline bfloat_bits(x::Core.BFloat16) =
    Base.llvmcall("ret bfloat %0", Core.BFloat16, Tuple{Core.BFloat16}, x)

@noinline function bfloat_choose(flag::Bool, a::Core.BFloat16, b::Core.BFloat16)
    x = flag ? a : b
    Base.llvmcall("ret bfloat %0", Core.BFloat16, Tuple{Core.BFloat16}, x)
end

if ccall(:jl_get_LLVM_VERSION, UInt32, ()) != 0
    @testset "BFloat16 call boundaries" begin
        for bits in (0x0001, 0x8000, 0x3f80, 0x7f81)
            a = reinterpret(Core.BFloat16, bits)
            b = reinterpret(Core.BFloat16, ~bits)
            @test reinterpret(UInt16, bfloat_bits(a)) == bits
            @test reinterpret(UInt16, bfloat_choose(true, a, b)) == bits
            @test reinterpret(UInt16, bfloat_choose(false, a, b)) == ~bits
        end
    end
end
