struct _WriteDesc
    image_width::UInt32
    image_length::UInt32
    time_count::UInt32
    tile_size::UInt16
    samples_per_pixel::UInt16
    dtype::Cint
    transform::Ptr{Cdouble}
    epsg::UInt32
    pixel_is_point::Cint
    frame_unit::UInt8
    band_texts::Ptr{Ptr{UInt8}}
    band_text_count::UInt64
    time_type::UInt8
    time::Ptr{Int64}
    time_coords::UInt64
    crs_projjson::Ptr{UInt8}
end

function _payloads(frames::FrameTable)
    payloads = frames.compressed
    length(payloads) == length(frames.data) || throw(ArgumentError(
        "compressed must have one entry per frame"))
    missing = findfirst(isnothing, payloads)
    missing === nothing || throw(ArgumentError("frame $missing has no compressed bytes"))
    return Vector{Vector{UInt8}}(payloads)
end

function _transform(transform)
    values = transform isa Union{Tuple,AbstractVector} ? collect(transform) : []
    length(values) in (6, 9) && all(v -> v isa Real && !(v isa Bool), values) ||
        throw(ArgumentError("a transform is six coefficients " *
                            "(x_res, row_rot, x_origin, col_rot, y_res, y_origin)"))
    length(values) == 9 && values[7:9] != [0, 0, 1] &&
        throw(ArgumentError("a nine-value affine transform must end in (0, 0, 1)"))
    return Cdouble[values[i] for i in 1:6]
end

const RUMI_CRS_USER_DEFINED = UInt32(32767)

function _epsg(code)
    code !== nothing && 1 <= code <= typemax(UInt32) ||
        throw(ArgumentError("crs must be an EPSG code such as 32631 or \"EPSG:32631\""))
    return UInt32(code)
end

# ArchGDAL turns any other CRS into PROJJSON through ext/RumiArchGDALExt.jl.
struct _GDAL end
function _crs_definition end

# The model rumi stores for an EPSG code, or 0 for a code its table lacks.
_epsg_model(code) = ccall(_sym(:rumi_epsg_model), UInt16, (UInt32,), code)

# The EPSG code, and the PROJJSON of a CRS with no EPSG code.
function _crs(crs)
    code = nothing
    if crs isa Real
        code = _epsg(crs isa Integer && !(crs isa Bool) ? crs : nothing)
    elseif crs isa AbstractString
        m = match(r"^(?:[Ee][Pp][Ss][Gg]:)?([0-9]+)$", strip(crs))
        if m !== nothing
            code = _epsg(tryparse(Int, m.captures[1]))
        elseif startswith(crs, "{")
            # PROJJSON text goes in as given; the core checks it.
            '\0' in crs && throw(ArgumentError(
                "crs contains a NUL character, which a C string cannot carry"))
            return RUMI_CRS_USER_DEFINED, String(crs)
        end
    end
    gdal = Base.get_extension(@__MODULE__, :RumiArchGDALExt) !== nothing
    if code !== nothing
        # A code rumi's EPSG table lacks, newer than the table or deprecated,
        # goes in as PROJJSON when ArchGDAL can write it; otherwise the core
        # refuses it.
        (_epsg_model(code) != 0 || !gdal) && return code, nothing
        crs = "EPSG:$code"
    end
    gdal || throw(ArgumentError(
        "crs $(repr(crs)) is not an EPSG code; rumi stores it as PROJJSON, " *
        "which needs ArchGDAL: run `using ArchGDAL` first"))
    return Base.invokelatest(_crs_definition, _GDAL(), crs)
end

# The core checks the count, emptiness, UTF-8 and uniqueness of the texts.
function _band_texts(bands)
    bands isa AbstractSet && throw(ArgumentError(
        "bands must be ordered; a set cannot preserve band order"))
    bands isa Union{AbstractVector,Tuple} || throw(ArgumentError(
        "bands is a vector or tuple with one text per band; wrap a single text as " *
        "bands=[$(repr(bands))]"))
    texts = String[]
    for (band, text) in enumerate(bands)
        text isa AbstractString || throw(ArgumentError(
            "a band text is a string, got $(typeof(text)) for band $band"))
        '\0' in text && throw(ArgumentError(
            "band $band text contains a NUL character, which a C string cannot carry"))
        push!(texts, String(text))
    end
    return texts
end

"""
    write(path, frames; bands, time, transform=nothing, crs=nothing,
          pixel_is_point=false) -> Vector{UInt8}

Write the compressed frames of the FrameTable `frames` and return the external
header. Every frame needs compressed bytes. A failed write removes the
incomplete file.

`bands` names each band, as a vector or tuple of strings. `time` has one
`Date`, `DateTime` or ISO string per step, or a `(start, end)` pair per step.
Dates and datetimes are UTC. `transform` takes six rasterio-order affine
coefficients and requires a `crs`: an EPSG code such as `32631` or
`"EPSG:32631"`, or PROJJSON text, stored as given. Any other CRS, such as
`"ESRI:54009"` or a PROJ string, needs `using ArchGDAL` and is stored as its
EPSG code when it is that CRS, else as PROJJSON. Only a 2-D geographic or
projected CRS is stored.
"""
function write(path::AbstractString, frames::FrameTable{T}; bands, time,
               transform=nothing, crs=nothing, pixel_is_point=false) where {T}
    pixel_is_point isa Bool || throw(ArgumentError(
        "pixel_is_point must be true or false, got $(repr(pixel_is_point))"))
    payloads = _payloads(frames)
    coefficients = transform === nothing ? Cdouble[] : _transform(transform)
    epsg, projjson = crs === nothing ? (UInt32(0), nothing) : _crs(crs)
    texts = _band_texts(bands)
    kind, seconds = _time_axis(time)

    out = Ref{Ptr{UInt8}}(C_NULL)
    out_size = Ref{Csize_t}(0)
    GC.@preserve payloads coefficients texts seconds projjson begin
        text_ptrs = [pointer(text) for text in texts]
        frame_ptrs = [pointer(payload) for payload in payloads]
        sizes = Csize_t[length(payload) for payload in payloads]
        GC.@preserve text_ptrs frame_ptrs sizes begin
            desc = _WriteDesc(
                frames.image_width, frames.image_length, frames.time_count,
                frames.tile_size, frames.bands, _dtype_code(T),
                isempty(coefficients) ? C_NULL : pointer(coefficients), epsg,
                pixel_is_point, frames.frame_unit,
                pointer(text_ptrs), length(texts), kind, pointer(seconds), length(seconds),
                projjson === nothing ? C_NULL : pointer(projjson),
            )
            _check(ccall(
                _sym(:rumi_write), Cint,
                (Cstring, Ref{_WriteDesc}, Ptr{Ptr{UInt8}}, Ptr{Csize_t}, Csize_t,
                 Ref{Ptr{UInt8}}, Ref{Csize_t}),
                expanduser(path), desc, frame_ptrs, sizes, length(frame_ptrs),
                out, out_size,
            ))
        end
    end
    try
        return copy(unsafe_wrap(Vector{UInt8}, out[], out_size[]))
    finally
        ccall(_sym(:rumi_free), Cvoid, (Ptr{Cvoid},), out[])
    end
end
