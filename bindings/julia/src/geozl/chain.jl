# tools/sync_chains.py copies this file from GeoZL. Change it there.

# The numbers of geozl_codec_kind in geozl/chain.h.
const _KINDS = Dict{DataType,Cint}([
    zip((Nodata, QuantLinear, QuantLog, QuantSqrt, Delta, Planar, Med, Average, WpStatic,
         Categorical, Sparse, Pfor, Lanes, Wavelet), 0:13)...,
    zip((OpenZL.Zigzag, OpenZL.DeltaInt, OpenZL.DivideBy, OpenZL.RangePack,
         OpenZL.TransposeSplit, OpenZL.TokenizeNumeric, OpenZL.Float16Deconstruct,
         OpenZL.BFloat16Deconstruct, OpenZL.Float32Deconstruct, OpenZL.Entropy, OpenZL.Huffman,
         OpenZL.Fse, OpenZL.Zstd, OpenZL.FieldLz, OpenZL.Bitpack, OpenZL.Flatpack,
         OpenZL.Constant, OpenZL.Compress, OpenZL.Store), 100:118)...])

_arguments(::Codec) = ""
_arguments(c::Nodata) = isnan(c.value) ? "" : repr(c.value)
_arguments(c::Union{QuantLinear,QuantLog}) = repr(c.max_error)
_arguments(c::QuantSqrt) =
    repr(c.max_error) * (c.a === nothing ? "" : "; a = $(repr(c.a)), b = $(repr(c.b))")
_arguments(c::_Predictor) = c == typeof(c)() ? "" : "axis = $(c.axis)"
_arguments(c::OpenZL.DivideBy) = c.divisor === nothing ? "" : "divisor = $(c.divisor)"
_arguments(c::OpenZL.TokenizeNumeric) = c.sort ? "sort = true" : ""
_arguments(c::Union{OpenZL.Zstd,OpenZL.FieldLz}) =
    c.compression_level === nothing ? "" : "compression_level = $(c.compression_level)"

# The type prints with its module when the session did not import the name.
Base.show(io::IO, c::Codec) = print(io, typeof(c), "(", _arguments(c), ")")

function _show_list(io, list)
    print(io, "[")
    join(io, list, ", ")
    print(io, "]")
end

function Base.show(io::IO, g::Group)
    print(io, Group, "(")
    _show_list(io, g.bands)
    print(io, "; rmse = ", repr(g.rmse))
    if !isempty(g.predicted_by)
        print(io, ", predicted_by = ")
        _show_list(io, g.predicted_by)
    end
    print(io, ")")
end

function Base.show(io::IO, c::Wavelet)
    print(io, Wavelet, "(")
    _show_list(io, c.groups)
    print(io, ")")
end

function Base.show(io::IO, c::_OpenZLCodec)
    name = sprint(print, typeof(c); context = io)
    session = get(io, :module, Main)
    if isdefined(session, :OpenZL) && getfield(session, :OpenZL) === OpenZL
        name = chopprefix(name, "Rumi.GeoZL.")
    end
    print(io, name, "(", _arguments(c), ")")
end

# wavelet_group in geozl/wavelet_params.h.
struct _CGroup
    num_planes::UInt8
    planes::NTuple{8,UInt8}
    predicted_by::UInt8
    rmse::Cdouble
end

_CGroup() = _CGroup(0, ntuple(zero, 8), 0, 0)
_CGroup(g::Group) =
    _CGroup(length(g.bands), ntuple(k -> get(g.bands, k, 1) - 1, 8),
            sum(place -> 1 << (place - 1), g.predicted_by; init = 0), g.rmse)

# geozl_codec in geozl/chain.h.
struct _CCodec
    kind::Cint
    axis::Cint
    error::Cdouble
    a::Cdouble
    b::Cdouble
    nodata::UInt64
    divisor::UInt64
    level::Cint
    sort::Cint
    num_groups::Csize_t
    groups::NTuple{8,_CGroup}
end

# The check of the chain refuses more than 8 groups.
_c_codec(c::Codec; axis = 0, error = 0, a = 0, b = 0, nodata = 0, divisor = 0, level = 0,
         sort = 0, groups = ()) =
    _CCodec(_KINDS[typeof(c)], axis, error, a, b, nodata, divisor, level, sort,
            length(groups), ntuple(k -> k <= length(groups) ? _CGroup(groups[k]) : _CGroup(), 8))

_to_c(T, c::Codec) = _c_codec(c)
_to_c(T, c::Nodata) = _c_codec(c; nodata = _nodata_bits(T, c.value))
_to_c(T, c::QuantLinear) = _c_codec(c; error = c.max_error)
_to_c(T, c::QuantLog) = _c_codec(c; error = _percent(c.max_error))
_to_c(T, c::QuantSqrt) =
    _c_codec(c; error = c.max_error, a = something(c.a, 0), b = something(c.b, 0))
_to_c(T, c::_Predictor) = _c_codec(c; axis = -c.axis)
_to_c(T, c::Wavelet) = _c_codec(c; groups = c.groups)
_to_c(T, c::OpenZL.DivideBy) = _c_codec(c; divisor = something(c.divisor, 0))
_to_c(T, c::OpenZL.TokenizeNumeric) = _c_codec(c; sort = c.sort)
_to_c(T, c::Union{OpenZL.Zstd,OpenZL.FieldLz}) =
    _c_codec(c; level = something(c.compression_level, 0))

# A list of codecs as C reads it for samples of type T.
function _c_chain(::Type{T}, codecs) where {T}
    for c in codecs
        T <: Sample || !(c isa Union{Nodata,_Quantizer,Wavelet}) ||
            throw(ArgumentError("$(nameof(typeof(c))) does not take $T samples"))
    end
    return _CCodec[_to_c(T, c) for c in codecs]
end

# The groups of a satellite, from the table of the C library.
function _product(name, rmse)
    out = Ref{_CCodec}()
    ccall(_sym(:rumi_geozl_product), Cint, (Cstring, Cdouble, Ref{_CCodec}), name,
          _number(rmse, "rmse"), out)
    return Wavelet([Group(Int.(g.planes[1:g.num_planes]) .+ 1; rmse = g.rmse,
                          predicted_by = findall(k -> g.predicted_by >> (k - 1) & 1 == 1, 1:8))
                    for g in out[].groups[1:out[].num_groups]])
end

"""
    Chain

A checked list of codecs from [`chain`](@ref), which `codecs` holds as a tuple.
It keeps no state, so one chain serves tiles of different shapes and types, also
from several tasks at once.
"""
struct Chain
    codecs::Tuple{Vararg{Codec}}

    function Chain(codecs)
        for c in codecs
            c isa Codec ||
                throw(ArgumentError("a chain takes codecs, such as Planar(), not $(repr(c))"))
        end
        # The check does not look at the nodata, and a Float64 holds any.
        list = _c_chain(Float64, codecs)
        _check(ccall(_sym(:rumi_geozl_chain_check), Cint, (Ptr{_CCodec}, Csize_t),
                     list, length(list)))
        return new(codecs)
    end
end

Base.:(==)(a::Chain, b::Chain) = a.codecs == b.codecs
Base.hash(c::Chain, h::UInt) = hash(c.codecs, hash(Chain, h))

function Base.show(io::IO, c::Chain)
    print(io, "Rumi.GeoZL.chain(")
    join(io, c.codecs, ", ")
    print(io, ")")
end

"""
    chain(codecs...) -> Chain

List the codecs that a tile goes through, in order. The last one stores it.

```julia
using Rumi.GeoZL: Planar, Pfor, OpenZL

Rumi.GeoZL.chain(Planar(), OpenZL.Zigzag(), Pfor())
```

[`Nodata`](@ref) keeps the samples without data apart, and goes first. The
quantizers [`QuantLinear`](@ref), [`QuantLog`](@ref) and [`QuantSqrt`](@ref) round
the samples, and go first or right after it.

[`Delta`](@ref), [`Planar`](@ref), [`Med`](@ref), [`Average`](@ref) and
[`WpStatic`](@ref) subtract from each sample a guess made with its neighbours,
and [`OpenZL.Zigzag`](@ref) writes what is left without a sign. They take any
order.

[`Categorical`](@ref), [`Sparse`](@ref), [`Pfor`](@ref) and [`Lanes`](@ref) end a
chain. So does [`Wavelet`](@ref), which stores a satellite image with all its bands.
[`EcL1C`](@ref), [`EcL2A`](@ref), [`EcLandsatL1`](@ref) and [`EcLandsatL2`](@ref)
return the one for the bands of a satellite.

[`GeoZL.OpenZL`](@ref) has the codecs of OpenZL that a chain takes, some for the
middle and some for the end.

A wrong order or error bound throws `ArgumentError`.
"""
chain(codecs...) = Chain(codecs)
