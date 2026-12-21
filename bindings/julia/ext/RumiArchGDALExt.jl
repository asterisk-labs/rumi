module RumiArchGDALExt

using ArchGDAL: ArchGDAL, GDAL
import Rumi

const AG = ArchGDAL

_spatialref(crs::AG.AbstractSpatialRef) = crs
_spatialref(crs::AbstractString) = AG.importUserInput(String(crs))
_spatialref(crs::AG.GFT.GeoFormat) = AG.importCRS(crs)
_spatialref(crs) = throw(ArgumentError(
    "crs must be an EPSG code, PROJJSON text or a CRS ArchGDAL reads, " *
    "got $(typeof(crs))"))

# GDAL takes its options as a NULL-terminated list of C strings.
function _with_options(f, options::Vector{String})
    list = Ptr{UInt8}[pointer(option) for option in options]
    push!(list, C_NULL)
    return GC.@preserve options list f(reinterpret(Ptr{Cstring}, pointer(list)))
end

# The EPSG code of a CRS that carries one, is in rumi's table and is the same
# CRS as the code.
function _epsg(sr)
    GDAL.osrgetauthorityname(sr, C_NULL) == "EPSG" || return nothing
    code = tryparse(Int, something(GDAL.osrgetauthoritycode(sr, C_NULL), ""))
    code !== nothing && 0 < code <= typemax(UInt32) || return nothing
    Rumi._epsg_model(code) == 0 && return nothing
    coded = try
        AG.importEPSG(code)
    catch
        return nothing
    end
    same = _with_options(["IGNORE_DATA_AXIS_TO_SRS_AXIS_MAPPING=YES"]) do options
        GDAL.osrissameex(sr, coded, options)
    end
    return same == 1 ? code : nothing
end

function _projjson(sr)
    out = Ref{Cstring}(C_NULL)
    _with_options(["MULTILINE=NO"]) do options
        GDAL.osrexporttoprojjson(sr, out, options)
    end
    text = reinterpret(Ptr{UInt8}, out[])
    text == C_NULL && throw(ArgumentError("GDAL could not write this CRS as PROJJSON"))
    try
        return unsafe_string(text)
    finally
        GDAL.vsifree(text)
    end
end

# The core checks the PROJJSON and refuses what is not a 2-D geographic or
# projected CRS.
function Rumi._crs_definition(::Rumi._GDAL, crs)
    sr = try
        _spatialref(crs)
    catch err
        err isa ArgumentError && rethrow()
        throw(ArgumentError("crs $(repr(crs)) is not an EPSG code or a CRS GDAL " *
                            "reads: $(sprint(showerror, err))"))
    end
    code = _epsg(sr)
    code === nothing || return UInt32(code), nothing
    return Rumi.RUMI_CRS_USER_DEFINED, _projjson(sr)
end

end
