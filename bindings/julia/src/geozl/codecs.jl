# tools/sync_chains.py copies this file from GeoZL. Change it there.

"""
    Codec

A step of a [`chain`](@ref). A codec is a plain value and prints as the code
that builds it.
"""
abstract type Codec end

# By value, because QuantLinear(2) and QuantLinear(2.0) write the same frame.
_fields(c::Codec) = ntuple(i -> getfield(c, i), nfields(c))
Base.:(==)(a::T, b::T) where {T<:Codec} = isequal(_fields(a), _fields(b))
Base.hash(c::Codec, h::UInt) = hash(_fields(c), hash(typeof(c), h))

abstract type _Quantizer <: Codec end
abstract type _Predictor <: Codec end
abstract type _OpenZLCodec <: Codec end

function _number(value, name)
    value isa Real && !(value isa Bool) ||
        throw(ArgumentError("`$name` must be a number, got $(repr(value))"))
    return value
end

function _whole(value, name, range = 1:typemax(Int32))
    value isa Integer && !(value isa Bool) && value in range ||
        throw(ArgumentError("`$name` must be an integer from $(first(range)) to $(last(range)), " *
                            "got $(repr(value))"))
    return oftype(first(range), value)
end

function _flag(value, name)
    value isa Bool || throw(ArgumentError("`$name` must be true or false, got $(repr(value))"))
    return value
end

# The fraction that a text such as "1%" stands for.
function _percent(text)
    number = text isa AbstractString && endswith(text, '%') ? tryparse(Float64, chop(text)) : nothing
    number === nothing &&
        throw(ArgumentError("`max_error` is a percentage of each sample, such as \"1%\", " *
                            "got $(repr(text))"))
    return number / 100
end

"""
    Nodata(value = NaN)

Keep the samples equal to `value` apart from the others. They come back exactly,
also after a quantizer. Without a `value` it keeps the NaN of a float tile.
"""
struct Nodata <: Codec
    value::Real
    Nodata(value = NaN) = new(isnan(_number(value, "nodata")) ? NaN : value)
end

"""
    QuantLinear(max_error)

Round each sample to within `max_error` of its value.
"""
struct QuantLinear <: _Quantizer
    max_error::Real
    QuantLinear(max_error) = new(_number(max_error, "max_error"))
end

"""
    QuantLog(max_error)

Round each sample to within a percentage of its value, such as `"1%"`.
"""
struct QuantLog <: _Quantizer
    max_error::String
    QuantLog(max_error) = (_percent(max_error); new(max_error))
end

"""
    QuantSqrt(max_error; a = nothing, b = nothing)

Round each sample `x` to within `max_error * sqrt(a + b * x)`. That is
`max_error` standard deviations of the noise of a sensor that counts photons.
Without `a` and `b` every tile gets its own.
"""
struct QuantSqrt <: _Quantizer
    max_error::Real
    a::Union{Nothing,Real}
    b::Union{Nothing,Real}

    function QuantSqrt(max_error; a = nothing, b = nothing)
        _number(max_error, "max_error")
        a === nothing && b === nothing && return new(max_error, a, b)
        (a === nothing || b === nothing) &&
            throw(ArgumentError("QuantSqrt takes both `a` and `b`, or neither"))
        _number(a, "a")
        # C fits the noise when both are 0.
        iszero(_number(b, "b")) && throw(ArgumentError("`b` must be a positive number"))
        return new(max_error, a, b)
    end
end

"""
    Delta(; axis = 1)

Subtract the previous sample along `axis`, which counts the dimensions of the
tile. In an array shaped `(columns, rows, bands)` 1 is the pixel before in the
row, 2 is the row above and 3 is the previous band.
"""
struct Delta <: _Predictor
    axis::Int
    Delta(; axis = 1) = new(_whole(axis, "axis"))
end

"""
    Planar(; axis = 2)

Subtract `left + above - above left`. Above is the previous row, or the previous
band with `axis = 3`.
"""
struct Planar <: _Predictor
    axis::Int
    Planar(; axis = 2) = new(_whole(axis, "axis"))
end

"""
    Med(; axis = 2)

Subtract the median of left, above and `left + above - above left`, as JPEG-LS
does. `axis` is as in [`Planar`](@ref).
"""
struct Med <: _Predictor
    axis::Int
    Med(; axis = 2) = new(_whole(axis, "axis"))
end

"""
    Average(; axis = 2)

Subtract the mean of left and above. `axis` is as in [`Planar`](@ref).
"""
struct Average <: _Predictor
    axis::Int
    Average(; axis = 2) = new(_whole(axis, "axis"))
end

"""
    WpStatic(; axis = 2)

Subtract left plus a weighted sum of four samples above, with weights fitted to
each tile. `axis` is as in [`Planar`](@ref).
"""
struct WpStatic <: _Predictor
    axis::Int
    WpStatic(; axis = 2) = new(_whole(axis, "axis"))
end

"""
    Categorical()

End a chain of classes or masks of 1 or 2 bytes. It works as
[`OpenZL.FieldLz`](@ref) when one value fills almost all of the tile and as
[`OpenZL.Entropy`](@ref) otherwise.
"""
struct Categorical <: Codec end

"""
    Sparse()

End a chain where one value fills most of the tile. It stores the other values and
the distances between them.
"""
struct Sparse <: Codec end

"""
    Pfor()

End a chain with bit packing, which decodes fast. The name is short for patched
frame of reference.
"""
struct Pfor <: Codec end

"""
    Lanes()

End a chain with entropy coding that a GPU can decode. Each byte of the sample is a
lane with its own codes. On a CPU it also decodes faster than
[`OpenZL.Entropy`](@ref), for a slightly larger frame.
"""
struct Lanes <: Codec end

"""
    Group(bands; rmse, predicted_by = ())

Bands of a tile that [`Wavelet`](@ref) codes together.

`bands` are the places of 1 to 8 that look alike and have pixels of the same size,
counted from 1. `rmse` is the largest root mean square error of the group, in units
of the samples. It is measured over many samples, so a single one can be further off.

`predicted_by` has the groups that predict this one, or their places in the list
of `Wavelet`, counted from 1. They go before it, and have at most 16 bands in all.
"""
struct Group
    bands::Tuple{Vararg{Int}}
    rmse::Real
    predicted_by::Tuple{Vararg{Union{Int,Group}}}

    function Group(bands; rmse, predicted_by = ())
        length(bands) <= 8 ||
            throw(ArgumentError("a group takes 1 to 8 bands, got $(length(bands))"))
        return new(Tuple(_whole(band, "bands", 1:64) for band in bands),
                   _number(rmse, "rmse"),
                   Tuple(group isa Group ? group : _whole(group, "predicted_by", 1:8)
                         for group in _several(predicted_by)))
    end
end

# One group needs no list.
_several(groups) = groups isa Group ? (groups,) : groups

Base.:(==)(a::Group, b::Group) =
    a.bands == b.bands && isequal(a.rmse, b.rmse) && a.predicted_by == b.predicted_by
Base.hash(g::Group, h::UInt) = hash((g.bands, g.rmse, g.predicted_by), hash(Group, h))

# Where the groups that predict one are in the list. Their bands tell them apart.
function _places(some, groups)
    places = map(some) do group
        group isa Group ? findfirst(g -> g.bands == group.bands, groups) : group
    end
    nothing in places &&
        throw(ArgumentError("`predicted_by` has a group that is not in the list"))
    return Tuple(sort!(unique(places)))
end

"""
    Wavelet(groups)

Store a `UInt16` or `Int16` satellite image with all its bands and an error that
you choose, and end a chain. Every band goes in one of the `groups`, a list of
[`Group`](@ref).

A sample of 0 has no data in `UInt16`, and one of -32768 in `Int16`. Put
[`Nodata(v)`](@ref Nodata) in front for another value.
"""
struct Wavelet <: Codec
    groups::Tuple{Vararg{Group}}

    function Wavelet(groups)
        groups = _several(groups)
        for group in groups
            group isa Group ||
                throw(ArgumentError("Wavelet takes a list of Group, not $(repr(group))"))
        end
        return new(Tuple(Group(g.bands; rmse = g.rmse, predicted_by = _places(g.predicted_by, groups))
                         for g in groups))
    end
end

"""
    EcL1C(; rmse)

Return the [`Wavelet`](@ref) for the 13 bands of Sentinel-2 L1C. `rmse` is the
largest root mean square error of the bands of reflectance, in units of the samples.
A sample of 0 has no data in `UInt16`. In `Int16` it is a number like the others,
unless `Nodata(0)` goes in front.
"""
EcL1C(; rmse) = _product("EcL1C", rmse)

"""
    EcL2A(; rmse)

The same as [`EcL1C`](@ref) for the 12 bands of Sentinel-2 L2A.
"""
EcL2A(; rmse) = _product("EcL2A", rmse)

"""
    EcLandsatL1(; rmse)

The same as [`EcL1C`](@ref) for the 11 bands of Landsat 8 and 9 Level 1.
"""
EcLandsatL1(; rmse) = _product("EcLandsatL1", rmse)

"""
    EcLandsatL2(; rmse)

The same as [`EcL1C`](@ref) for the 8 bands of Landsat 8 and 9 Level 2.
"""
EcLandsatL2(; rmse) = _product("EcLandsatL2", rmse)
