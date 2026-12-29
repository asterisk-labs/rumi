# tools/sync_chains.py copies this file from GeoZL. Change it there.

"""
    Rumi.GeoZL.OpenZL

The codecs of OpenZL that fit in a [`chain`](@ref GeoZL.chain), under the names of
its Python package.

[`Zigzag`](@ref OpenZL.Zigzag), [`DeltaInt`](@ref OpenZL.DeltaInt),
[`DivideBy`](@ref OpenZL.DivideBy), [`RangePack`](@ref OpenZL.RangePack),
[`TransposeSplit`](@ref OpenZL.TransposeSplit),
[`TokenizeNumeric`](@ref OpenZL.TokenizeNumeric),
[`Float16Deconstruct`](@ref OpenZL.Float16Deconstruct),
[`BFloat16Deconstruct`](@ref OpenZL.BFloat16Deconstruct) and
[`Float32Deconstruct`](@ref OpenZL.Float32Deconstruct) go before the end.

[`Entropy`](@ref OpenZL.Entropy), [`Huffman`](@ref OpenZL.Huffman),
[`Fse`](@ref OpenZL.Fse), [`Zstd`](@ref OpenZL.Zstd),
[`FieldLz`](@ref OpenZL.FieldLz), [`Bitpack`](@ref OpenZL.Bitpack),
[`Flatpack`](@ref OpenZL.Flatpack), [`Constant`](@ref OpenZL.Constant),
[`Compress`](@ref OpenZL.Compress) and [`Store`](@ref OpenZL.Store) end a chain.
"""
module OpenZL

using ..GeoZL: _OpenZLCodec, _flag, _whole

"""
    Zigzag()

Store the signed differences of a predictor as small unsigned numbers. 0, -1, 1,
-2 and 2 become 0, 1, 2, 3 and 4. A chain without it works too, but small
negative differences look like large numbers there, and the frame is usually larger.
"""
struct Zigzag <: _OpenZLCodec end

"""
    DeltaInt()

Subtract the previous sample, with the tile as a single row.
[`Delta`](@ref GeoZL.Delta) starts again in every row and can take another
dimension.
"""
struct DeltaInt <: _OpenZLCodec end

"""
    DivideBy(; divisor = nothing)

Divide every sample by `divisor`, which has to divide them all. Without one it takes
the greatest that divides every sample of the tile. It reads signed samples as unsigned
numbers, so it refuses negative multiples of `divisor` unless that is a power of two.
"""
struct DivideBy <: _OpenZLCodec
    divisor::Union{Nothing,UInt64}
    DivideBy(; divisor = nothing) =
        new(divisor === nothing ? nothing :
            _whole(divisor, "divisor", UInt64(1):typemax(UInt64)))
end

"""
    RangePack()

Subtract the smallest sample and keep the bytes that the largest one needs.
"""
struct RangePack <: _OpenZLCodec end

"""
    TransposeSplit()

Put the first byte of every sample together, then the second, and so on. It does
not swap the dimensions of the tile.
"""
struct TransposeSplit <: _OpenZLCodec end

"""
    TokenizeNumeric(; sort = false)

Replace each value by its position in a table of the tile's values. It suits tiles
with few distinct ones. `sort = true` sorts the table, so close values have nearby
positions for a predictor after it.
"""
struct TokenizeNumeric <: _OpenZLCodec
    sort::Bool
    TokenizeNumeric(; sort = false) = new(_flag(sort, "sort"))
end

"""
    Float16Deconstruct()

Take the exponent of each `Float16` apart from its sign and its fraction. The chain
goes on with the exponents, and OpenZL compresses the rest.
"""
struct Float16Deconstruct <: _OpenZLCodec end

"""
    BFloat16Deconstruct()

The same as [`Float16Deconstruct`](@ref) for `bfloat16`.
"""
struct BFloat16Deconstruct <: _OpenZLCodec end

"""
    Float32Deconstruct()

The same as [`Float16Deconstruct`](@ref) for `Float32`.
"""
struct Float32Deconstruct <: _OpenZLCodec end

"""
    Entropy()

End a chain with short codes for the frequent samples, of 1 or 2 bytes. OpenZL
chooses [`Huffman`](@ref) or [`Fse`](@ref) for each tile. Wider samples need
[`TransposeSplit`](@ref) before it.
"""
struct Entropy <: _OpenZLCodec end

"""
    Huffman()

End a chain with Huffman codes, for samples of 1 or 2 bytes.
"""
struct Huffman <: _OpenZLCodec end

"""
    Fse()

End a chain with finite state entropy codes, one for each byte.
"""
struct Fse <: _OpenZLCodec end

function _level(value)
    value === nothing && return nothing
    level = _whole(value, "compression_level", -typemax(Int32):typemax(Int32))
    return iszero(level) ? nothing : level
end

"""
    Zstd(; compression_level = nothing)

End a chain with Zstandard. Samples of 2 bytes or more usually do better with
[`TransposeSplit`](@ref) before it. A higher `compression_level` takes longer to
write a smaller frame.
"""
struct Zstd <: _OpenZLCodec
    compression_level::Union{Nothing,Int32}
    Zstd(; compression_level = nothing) = new(_level(compression_level))
end

"""
    FieldLz(; compression_level = nothing)

End a chain with an LZ that looks for repeated samples, not bytes.
`compression_level` is as in [`Zstd`](@ref).
"""
struct FieldLz <: _OpenZLCodec
    compression_level::Union{Nothing,Int32}
    FieldLz(; compression_level = nothing) = new(_level(compression_level))
end

"""
    Bitpack()

End a chain with as many bits for every sample as the largest one needs.
"""
struct Bitpack <: _OpenZLCodec end

"""
    Flatpack()

End a chain of few different bytes, each stored as its position in a table.
"""
struct Flatpack <: _OpenZLCodec end

"""
    Constant()

End a chain whose samples are all the same, which is stored once.
"""
struct Constant <: _OpenZLCodec end

"""
    Compress()

End a chain with the codecs that OpenZL chooses for each tile.
"""
struct Compress <: _OpenZLCodec end

"""
    Store()

End a chain with the samples as they are.
"""
struct Store <: _OpenZLCodec end

end
