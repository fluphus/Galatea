// Wallpaper project — services/layout/Scene.h
// Serializable scene model (tiles on one physical-pixel canvas) plus validation.
#pragma once

#include <string>
#include <vector>

#include "common/Json.h"
#include "layout/LayoutMath.h"

namespace wp::layout {

struct Scene {
    std::string name = "default";
    // Canvas size in physical pixels; {0,0} means "use the monitor's physical
    // size" (the app should write the resolved size back before composing).
    SizeI canvas;
    std::vector<TileSpec> tiles;
};

// Sensible default: one centered, aspect-preserving tile covering the canvas.
Scene DefaultScene(SizeI canvasPhysical);

// Returns the scene canvas if positive, otherwise `monitorPhysical`.
SizeI ResolveCanvas(const Scene& scene, SizeI monitorPhysical);

// Structural validation: unique non-empty ids, positive source/dest sizes,
// crop inside [0,1], opacity in [0,1], finite tolerance, canvas non-negative.
// An empty tile list is allowed. `error` receives a human-readable reason.
bool ValidateScene(const Scene& scene, std::string* error);

json::Value SceneToJson(const Scene& scene);
bool SceneFromJson(const json::Value& value, Scene& scene, std::string* error);

std::vector<TilePlacement> LayOutScene(const Scene& scene, SizeI monitorPhysical);

}  // namespace wp::layout
