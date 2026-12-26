// Wallpaper project — services/layout/Scene.cpp
#include "layout/Scene.h"

#include <algorithm>
#include <cmath>

namespace wp::layout {
namespace {

using wp::json::Value;

int ClampInt64ToInt(int64_t value, int fallback) {
    if (value < INT32_MIN || value > INT32_MAX) return fallback;
    return static_cast<int>(value);
}

bool ReadSizeField(const Value& object, const char* key, SizeI fallback, bool required, SizeI& out,
                   std::string_view context, std::string* error) {
    const Value* member = object.find(key);
    if (!member || !member->is_object()) {
        if (required) {
            if (error) *error = std::string(context) + ": missing object '" + key + "'";
            return false;
        }
        out = fallback;
        return true;
    }
    const int64_t width = json::GetInt(*member, "width", fallback.width);
    const int64_t height = json::GetInt(*member, "height", fallback.height);
    out = SizeI{ClampInt64ToInt(width, fallback.width), ClampInt64ToInt(height, fallback.height)};
    return true;
}

bool ReadRectField(const Value& object, const char* key, RectI fallback, bool required, RectI& out,
                   std::string_view context, std::string* error) {
    const Value* member = object.find(key);
    if (!member || !member->is_object()) {
        if (required) {
            if (error) *error = std::string(context) + ": missing object '" + key + "'";
            return false;
        }
        out = fallback;
        return true;
    }
    out.x = ClampInt64ToInt(json::GetInt(*member, "x", fallback.x), fallback.x);
    out.y = ClampInt64ToInt(json::GetInt(*member, "y", fallback.y), fallback.y);
    out.width = ClampInt64ToInt(json::GetInt(*member, "width", fallback.width), fallback.width);
    out.height = ClampInt64ToInt(json::GetInt(*member, "height", fallback.height), fallback.height);
    return true;
}

bool ReadRectFField(const Value& object, const char* key, RectF fallback, RectF& out,
                    std::string_view context, std::string* error) {
    const Value* member = object.find(key);
    if (!member) {
        out = fallback;
        return true;
    }
    if (!member->is_object()) {
        if (error) *error = std::string(context) + ": '" + key + "' must be an object";
        return false;
    }
    out.x = json::GetDouble(*member, "x", fallback.x);
    out.y = json::GetDouble(*member, "y", fallback.y);
    out.width = json::GetDouble(*member, "width", fallback.width);
    out.height = json::GetDouble(*member, "height", fallback.height);
    return true;
}

Value MakeSize(SizeI size) {
    Value object = Value::MakeObject();
    object["width"] = Value(size.width);
    object["height"] = Value(size.height);
    return object;
}

Value MakeRect(RectI rect) {
    Value object = Value::MakeObject();
    object["x"] = Value(rect.x);
    object["y"] = Value(rect.y);
    object["width"] = Value(rect.width);
    object["height"] = Value(rect.height);
    return object;
}

Value MakeRectF(RectF rect) {
    Value object = Value::MakeObject();
    object["x"] = Value(rect.x);
    object["y"] = Value(rect.y);
    object["width"] = Value(rect.width);
    object["height"] = Value(rect.height);
    return object;
}

Value TileToJson(const TileSpec& tile) {
    Value object = Value::MakeObject();
    object["id"] = Value(tile.id);
    object["source"] = MakeSize(tile.source);
    object["dest"] = MakeRect(tile.dest);
    object["mode"] = Value(ToString(tile.mode));
    object["crop"] = MakeRectF(tile.crop);
    object["preferIntegerScale"] = Value(tile.preferIntegerScale);
    object["integerScaleTolerance"] = Value(tile.integerScaleTolerance);
    object["zOrder"] = Value(tile.zOrder);
    object["opacity"] = Value(tile.opacity);
    return object;
}

bool TileFromJson(const Value& value, TileSpec& tile, std::string_view context, std::string* error) {
    if (!value.is_object()) {
        if (error) *error = std::string(context) + ": tile must be an object";
        return false;
    }
    tile.id = json::GetString(value, "id", "");
    if (!ReadSizeField(value, "source", tile.source, /*required=*/true, tile.source, context, error)) {
        return false;
    }
    if (!ReadRectField(value, "dest", tile.dest, /*required=*/true, tile.dest, context, error)) {
        return false;
    }
    const std::string mode = json::GetString(value, "mode", ToString(tile.mode));
    const auto parsedMode = ScaleModeFromString(mode);
    if (!parsedMode) {
        if (error) *error = std::string(context) + ": invalid mode '" + mode + "' (fit|fill|stretch)";
        return false;
    }
    tile.mode = *parsedMode;
    if (!ReadRectFField(value, "crop", tile.crop, tile.crop, context, error)) return false;
    tile.preferIntegerScale = json::GetBool(value, "preferIntegerScale", tile.preferIntegerScale);
    tile.integerScaleTolerance = json::GetDouble(value, "integerScaleTolerance", tile.integerScaleTolerance);
    tile.zOrder = ClampInt64ToInt(json::GetInt(value, "zOrder", tile.zOrder), tile.zOrder);
    tile.opacity = json::GetDouble(value, "opacity", tile.opacity);
    return true;
}

}  // namespace

Scene DefaultScene(SizeI canvasPhysical) {
    Scene scene;
    scene.name = "default";
    scene.canvas = canvasPhysical;
    if (canvasPhysical.width <= 0 || canvasPhysical.height <= 0) {
        scene.canvas = SizeI{1920, 1080};
    }
    TileSpec tile;
    tile.id = "main";
    tile.source = SizeI{1920, 1080};
    tile.dest = RectI{0, 0, scene.canvas.width, scene.canvas.height};
    tile.mode = ScaleMode::Fit;
    scene.tiles.push_back(tile);
    return scene;
}

SizeI ResolveCanvas(const Scene& scene, SizeI monitorPhysical) {
    if (scene.canvas.width > 0 && scene.canvas.height > 0) return scene.canvas;
    if (monitorPhysical.width > 0 && monitorPhysical.height > 0) return monitorPhysical;
    return SizeI{1920, 1080};
}

bool ValidateScene(const Scene& scene, std::string* error) {
    if (scene.canvas.width < 0 || scene.canvas.height < 0) {
        if (error) *error = "scene.canvas must not be negative";
        return false;
    }
    std::vector<std::string> ids;
    for (size_t i = 0; i < scene.tiles.size(); ++i) {
        const TileSpec& tile = scene.tiles[i];
        const std::string context = "scene.tiles[" + std::to_string(i) + "]";
        if (tile.id.empty()) {
            if (error) *error = context + ": id must not be empty";
            return false;
        }
        if (std::find(ids.begin(), ids.end(), tile.id) != ids.end()) {
            if (error) *error = context + ": duplicate id '" + tile.id + "'";
            return false;
        }
        ids.push_back(tile.id);
        if (tile.source.width <= 0 || tile.source.height <= 0) {
            if (error) *error = context + ": source size must be positive";
            return false;
        }
        if (tile.dest.width <= 0 || tile.dest.height <= 0) {
            if (error) *error = context + ": dest size must be positive";
            return false;
        }
        if (!std::isfinite(tile.crop.x) || !std::isfinite(tile.crop.y) ||
            !std::isfinite(tile.crop.width) || !std::isfinite(tile.crop.height) || tile.crop.width <= 0.0 ||
            tile.crop.height <= 0.0 || tile.crop.x < 0.0 || tile.crop.y < 0.0 ||
            tile.crop.x + tile.crop.width > 1.0 + 1e-9 || tile.crop.y + tile.crop.height > 1.0 + 1e-9) {
            if (error) *error = context + ": crop must be inside [0,1] with positive size";
            return false;
        }
        if (!std::isfinite(tile.opacity) || tile.opacity < 0.0 || tile.opacity > 1.0) {
            if (error) *error = context + ": opacity must be in [0,1]";
            return false;
        }
        if (!std::isfinite(tile.integerScaleTolerance) || tile.integerScaleTolerance < 0.0 ||
            tile.integerScaleTolerance > 1.0) {
            if (error) *error = context + ": integerScaleTolerance must be in [0,1]";
            return false;
        }
    }
    return true;
}

json::Value SceneToJson(const Scene& scene) {
    Value object = Value::MakeObject();
    object["name"] = Value(scene.name);
    object["canvas"] = MakeSize(scene.canvas);
    Value tiles = Value::MakeArray();
    for (const auto& tile : scene.tiles) tiles.push_back(TileToJson(tile));
    object["tiles"] = std::move(tiles);
    return object;
}

bool SceneFromJson(const json::Value& value, Scene& scene, std::string* error) {
    if (!value.is_object()) {
        if (error) *error = "scene: expected an object";
        return false;
    }
    Scene parsed = scene;  // keep caller defaults for optional fields
    parsed.name = json::GetString(value, "name", parsed.name);
    const Value* canvas = value.find("canvas");
    if (canvas) {
        if (!canvas->is_object()) {
            if (error) *error = "scene.canvas: expected an object";
            return false;
        }
        parsed.canvas.width = ClampInt64ToInt(json::GetInt(*canvas, "width", parsed.canvas.width),
                                              parsed.canvas.width);
        parsed.canvas.height = ClampInt64ToInt(json::GetInt(*canvas, "height", parsed.canvas.height),
                                               parsed.canvas.height);
    }
    const Value* tiles = value.find("tiles");
    if (tiles) {
        if (!tiles->is_array()) {
            if (error) *error = "scene.tiles: expected an array";
            return false;
        }
        std::vector<TileSpec> parsedTiles;
        parsedTiles.reserve(tiles->size());
        for (size_t i = 0; i < tiles->size(); ++i) {
            TileSpec tile;
            if (!TileFromJson(tiles->at(i), tile, "scene.tiles[" + std::to_string(i) + "]", error)) {
                return false;
            }
            parsedTiles.push_back(std::move(tile));
        }
        parsed.tiles = std::move(parsedTiles);
    }
    if (!ValidateScene(parsed, error)) return false;
    scene = std::move(parsed);
    return true;
}

std::vector<TilePlacement> LayOutScene(const Scene& scene, SizeI monitorPhysical) {
    return ComputeScenePlacements(scene.tiles, ResolveCanvas(scene, monitorPhysical));
}

}  // namespace wp::layout
