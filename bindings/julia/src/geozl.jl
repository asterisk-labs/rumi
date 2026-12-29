"""
    Rumi.GeoZL

Compress frames with the GeoZL linked into Rumi. List the codecs that a frame
goes through with [`GeoZL.chain`](@ref), then pass the bytes from
[`GeoZL.compress`](@ref) to `Rumi.write`.

This is the part of GeoZL.jl that writes a frame, with the same codecs and the
same bytes. `profile`, which tries chains on a tile, and `decompress` are only in
that package.
"""
module GeoZL

import ..Rumi: _check, _dtype, _dtype_code, _sym

"""
The eleven element types whose values GeoZL reads, 8 to 64 bit integers and 16
to 64 bit floats. [`Nodata`](@ref), the quantizers and [`Wavelet`](@ref) need one of
them. The others take any sample of Rumi up to 8 bytes.
"""
const Sample = Union{UInt8,UInt16,UInt32,UInt64,Int8,Int16,Int32,Int64,
                     Float16,Float32,Float64}

include("geozl/codecs.jl")
include("geozl/openzl.jl")

# The Rumi name of a sample type, such as "uint16".
_name(::Type{T}) where {T} = _dtype(_dtype_code(T))[2]

function _convert_nodata(::Type{T}, nodata) where {T}
    name = _name(T)
    T <: Sample || throw(ArgumentError("nodata needs an element type GeoZL knows, got $name"))
    if isnan(nodata) && !(T <: AbstractFloat)
        throw(ArgumentError("a $name tile has no NaN, so nodata needs a value"))
    end
    value = try
        convert(T, nodata)
    catch err
        err isa Union{InexactError,DivideError,MethodError} || rethrow()
        throw(ArgumentError("nodata $nodata does not fit $name"))
    end
    isinf(value) && !isinf(nodata) && throw(ArgumentError("nodata $nodata does not fit $name"))
    return value
end

# The bits of one sample, as rumi_geozl_codec holds a nodata.
function _nodata_bits(::Type{T}, nodata) where {T}
    value = _convert_nodata(T, nodata)
    T === Float16 && !isnan(value) &&
        throw(ArgumentError("a half float carries no sentinel, NaN still works on one"))
    bits = sizeof(T) == 1 ? UInt8 : sizeof(T) == 2 ? UInt16 : sizeof(T) == 4 ? UInt32 : UInt64
    return UInt64(reinterpret(bits, value))
end

include("geozl/chain.jl")

# Array{T}(x) refuses an x whose first index is not 1.
_dense(::Type{T}, x) where {T} = x isa Array{T} ? x : copyto!(Array{T}(undef, size(x)), x)

# Dense samples of x. Missing values take the value of Nodata, or NaN in a float
# tile.
function _samples(x::AbstractArray, codecs)
    T = nonmissingtype(eltype(x))
    # Union{} otherwise passes the subtype check below.
    T === Union{} && throw(ArgumentError("`x` holds no samples, only missing values"))
    name = _name(T)
    (eltype(x) === T || !any(ismissing, x)) && return _dense(T, x)
    marked = !isempty(codecs) && codecs[1] isa Nodata
    marked || T <: Union{Float16,Float32,Float64} ||
        throw(ArgumentError("`x` has missing values, which $name cannot hold. Put " *
                            "Nodata(value) in the chain"))
    fill = marked ? _convert_nodata(T, codecs[1].value) : T(NaN)
    return _dense(T, (ismissing(v) ? fill : v for v in x))
end

"""
    compress(x, chain) -> Vector{UInt8}

Compress the tile `x` with a [`chain`](@ref) and return the frame.

The first dimension of `x` runs along a row, as in the frames of `Rumi.frames`. A
vector is a single row, so it has no row above for [`Planar`](@ref).

`missing` is stored as the value of the [`Nodata`](@ref) in the chain. Without
one a float tile stores it as NaN, and an integer tile is refused. A quantizer
cuts its grid for each tile. It keeps NaN as NaN, and refuses an infinity that
`Nodata` does not mark.

A tile that the chain cannot take throws `ArgumentError`, and any other refusal
[`RumiError`](@ref).
"""
function compress(x::AbstractArray, chain::Chain)
    a = _samples(x, chain.codecs)
    codecs = _c_chain(eltype(a), chain.codecs)
    shape = Csize_t[reverse(size(a))...]
    out = Ref{Ptr{UInt8}}(C_NULL)
    out_size = Ref{Csize_t}(0)
    _check(GC.@preserve a ccall(_sym(:rumi_geozl_compress), Cint,
        (Ptr{_CCodec}, Csize_t, Cint, Ptr{Csize_t}, Csize_t, Ptr{Cvoid}, Ref{Ptr{UInt8}},
         Ref{Csize_t}),
        codecs, length(codecs), _dtype_code(eltype(a)), shape, length(shape), a, out, out_size))
    try
        return copy(unsafe_wrap(Vector{UInt8}, out[], out_size[]))
    finally
        ccall(_sym(:rumi_free), Cvoid, (Ptr{Cvoid},), out[])
    end
end

end
