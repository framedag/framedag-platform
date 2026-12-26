// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

namespace framedag_engine::typed_graph::detail {

PortSpec port(std::string name,
              std::string label,
              ValueType type,
              bool required = false,
              bool literal = false,
              json defaultValue = json(),
              json valueSchema = json::object(),
              json ui = json::object(),
              bool variadic = false)
{
    PortSpec p;
    p.name = std::move(name);
    p.label = std::move(label);
    p.type = type;
    p.required = required;
    p.literal = literal;
    p.variadic = variadic;
    p.defaultValue = std::move(defaultValue);
    p.valueSchema = std::move(valueSchema);
    p.ui = std::move(ui);
    return p;
}

PortSpec outPort(std::string name, std::string label, ValueType type, bool variadic = false)
{
    return port(std::move(name), std::move(label), type, false, false, json(), json::object(),
                json::object(), variadic);
}

NodeDescriptor descriptor(std::string typeId,
                          std::string displayName,
                          std::string category,
                          std::string description,
                          std::string spatialEffect,
                          std::vector<PortSpec> inputs,
                          std::vector<PortSpec> outputs)
{
    NodeDescriptor d;
    d.typeId = std::move(typeId);
    d.displayName = std::move(displayName);
    d.category = std::move(category);
    d.description = std::move(description);
    d.spatialEffect = std::move(spatialEffect);
    d.inputs = std::move(inputs);
    d.outputs = std::move(outputs);
    return d;
}

json enumSchema(std::initializer_list<const char*> values)
{
    json arr = json::array();
    for (const char* v : values) arr.push_back(v);
    return json{{"enum", arr}};
}

json numSchema(double minVal, double maxVal)
{
    return json{{"minimum", minVal}, {"maximum", maxVal}};
}

json intSchema(int64_t minVal, int64_t maxVal)
{
    return json{{"minimum", minVal}, {"maximum", maxVal}};
}

json sliderUi(double step, std::string unit = {})
{
    json ui{{"widget", "slider"}, {"step", step}};
    if (!unit.empty()) ui["unit"] = std::move(unit);
    return ui;
}

std::vector<NodeDescriptor> buildDescriptors()
{
    std::vector<NodeDescriptor> d;
    auto frameIn = [] { return port("frame", "Frame", ValueType::Frame, true, false); };
    auto maskOut = [] { return outPort("mask", "Mask", ValueType::Mask); };
    auto transformOut = [] { return outPort("transform", "Transform Matrix", ValueType::Transform2D); };

    // ---- color / tone -----------------------------------------------------
    d.push_back(descriptor(
        "image.exposure", "Exposure Compensation", "image.color",
        "Adjust exposure in linear light by EV (sRGB decode -> gain -> encode)", "none",
        {frameIn(),
         port("ev", "Exposure EV", ValueType::Float, false, true, 0.0,
              numSchema(-10.0, 10.0), sliderUi(0.1, "EV"))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.grayscale", "Grayscale Conversion", "image.color",
        "Convert color image to single-channel grayscale using Rec.601 / Rec.709 / average weights", "none",
        {frameIn(),
         port("weights", "Grayscale Weights", ValueType::Enum, false, true, "rec601",
              enumSchema({"rec601", "rec709", "average"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.channel_extract", "Channel Extraction", "image.color",
        "Extract R/G/B/gray channel according to pixel format semantics", "none",
        {frameIn(),
         port("channel", "Channel", ValueType::Enum, false, true, "R",
              enumSchema({"R", "G", "B", "GRAY"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.convert", "Pixel Format Conversion", "image.color",
        "Explicitly convert pixel format between BGR8 / RGB8 / GRAY8", "none",
        {frameIn(),
         port("format", "Target Format", ValueType::Enum, false, true, "bgr8",
              enumSchema({"bgr8", "rgb8", "gray8"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- geometry ---------------------------------------------------------
    d.push_back(descriptor(
        "image.resize", "Resize", "image.geometry",
        "Resize image with stretch/fit/pad modes and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("width", "Target Width", ValueType::Int, true, true, 640, intSchema(1, 16384)),
         port("height", "Target Height", ValueType::Int, true, true, 480, intSchema(1, 16384)),
         port("mode", "Resize Mode", ValueType::Enum, false, true, "stretch",
              enumSchema({"stretch", "fit", "fill"}), json{{"widget", "select"}}),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "area", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("pad_color", "Fill Color", ValueType::Color, false, true, "#000000"),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.rotate", "Rotate", "image.geometry",
        "Rotate image by angle (counter-clockwise positive) with canvas expansion and border fill", "transform",
        {frameIn(),
         port("angle", "Angle", ValueType::Float, false, true, 0.0,
              numSchema(-360.0, 360.0), sliderUi(1.0, "°")),
         port("expand", "Expand Canvas", ValueType::Bool, false, true, false),
         port("border", "Border Mode", ValueType::Enum, false, true, "constant",
              enumSchema({"constant", "replicate", "reflect"}),
              json{{"widget", "select"}}),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.crop", "Crop", "image.geometry",
        "Crop a rectangle and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "Width", ValueType::Int, true, true, 320, intSchema(1, 16384)),
         port("height", "Height", ValueType::Int, true, true, 240, intSchema(1, 16384)),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.flip", "Flip", "image.geometry",
        "Flip image horizontally/vertically and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("axis", "Flip Axis", ValueType::Enum, false, true, "horizontal",
              enumSchema({"horizontal", "vertical", "both"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    // ---- masks ------------------------------------------------------------
    d.push_back(descriptor(
        "mask.rect", "Rectangle Mask", "image.mask",
        "Generate a rectangle Mask in reference image space", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "Width", ValueType::Int, true, true, 100, intSchema(1, 16384)),
         port("height", "Height", ValueType::Int, true, true, 100, intSchema(1, 16384))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.ellipse", "Ellipse Mask", "image.mask",
        "Generate a filled ellipse Mask in reference image space", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("cx", "Center X", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("cy", "Center Y", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("rx", "Radius X", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0)),
         port("ry", "Radius Y", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.polygon", "Polygon Mask", "image.mask",
        "Generate a polygon Mask in reference image space (points is a JSON array of pixel coordinates)", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("points", "Vertices [[x,y],...]", ValueType::String, true, true,
              "[[20,20],[180,20],[100,160]]", json::object(),
              json{{"widget", "textarea"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.threshold", "Threshold Mask", "image.mask",
        "Threshold image luminance and output a Mask", "none",
        {frameIn(),
         port("threshold", "Threshold", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("invert", "Invert", ValueType::Bool, false, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.invert", "Invert Mask", "image.mask",
        "Invert Mask: m' = 255 - m", "none",
        {port("mask", "Mask", ValueType::Mask, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.combine", "Combine Masks", "image.mask",
        "AND/OR/XOR/difference of two Masks in the same space", "none",
        {port("mask_a", "Mask A", ValueType::Mask, true, false),
         port("mask_b", "Mask B", ValueType::Mask, true, false),
         port("mode", "Operation", ValueType::Enum, false, true, "and",
              enumSchema({"and", "or", "xor", "difference"}),
              json{{"widget", "select"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.feather", "Feather Mask", "image.mask",
        "Apply Gaussian feathering to Mask", "none",
        {port("mask", "Mask", ValueType::Mask, true, false),
         port("radius", "Feather Radius", ValueType::Float, false, true, 3.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.apply", "Apply Mask", "image.mask",
        "Keep pixels inside Mask and replace outside with the specified color", "none",
        {frameIn(),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("fill", "Fill Color", ValueType::Color, false, true, "#000000"),
         port("opacity", "Opacity", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "Invert Mask", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "mask.composite", "Composite Masks", "image.mask",
        "Composite foreground Frame over background Frame in linear light using Mask", "none",
        {port("fg", "Foreground Frame", ValueType::Frame, true, false),
         port("bg", "Background Frame", ValueType::Frame, true, false),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("opacity", "Opacity", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "Invert Mask", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- values / parameters ---------------------------------------------
    d.push_back(descriptor(
        "value.number", "Value", "value",
        "Float constant connectable to any Float parameter socket", "none",
        {port("value", "Value", ValueType::Float, false, true, 0.0)},
        {outPort("value", "Value", ValueType::Float)}));

    d.push_back(descriptor(
        "value.int", "Integer", "value",
        "Integer constant connectable to any Int parameter socket", "none",
        {port("value", "Value", ValueType::Int, false, true, 0,
              intSchema(-2147483648LL, 2147483647LL))},
        {outPort("value", "Value", ValueType::Int)}));

    d.push_back(descriptor(
        "value.bool", "Boolean", "value",
        "Boolean constant connectable to any Bool parameter socket", "none",
        {port("value", "Value", ValueType::Bool, false, true, false)},
        {outPort("value", "Value", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.color", "Color", "value",
        "Color constant connectable to any Color parameter socket", "none",
        {port("value", "Color", ValueType::Color, false, true, "#000000")},
        {outPort("value", "Color", ValueType::Color)}));

    d.push_back(descriptor(
        "value.math", "Math Operation", "value",
        "Scalar math operation: add/sub/mul/div/min/max/pow/clamp", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("c", "C (clamp upper bound)", ValueType::Float, false, true, 0.0),
         port("op", "Operation", ValueType::Enum, false, true, "add",
              enumSchema({"add", "sub", "mul", "div", "min", "max", "pow", "clamp"}),
              json{{"widget", "select"}})},
        {outPort("value", "Result", ValueType::Float)}));

    d.push_back(descriptor(
        "value.compare", "Comparison", "value",
        "Compare scalars and output Bool", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("op", "Comparison", ValueType::Enum, false, true, "gt",
              enumSchema({"gt", "ge", "lt", "le", "eq", "ne"}),
              json{{"widget", "select"}})},
        {outPort("value", "Result", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.switch", "Conditional Select", "value",
        "Output if_true when condition is true, otherwise if_false", "none",
        {port("condition", "Condition", ValueType::Bool, false, true, false),
         port("if_true", "If True", ValueType::Float, false, true, 1.0),
         port("if_false", "If False", ValueType::Float, false, true, 0.0)},
        {outPort("value", "Result", ValueType::Float)}));

    d.push_back(descriptor(
        "image.size", "Image Size", "image",
        "Read Frame width/height for dynamic parameter calculation in resize and other nodes", "none",
        {frameIn()},
        {outPort("width", "Width", ValueType::Int), outPort("height", "Height", ValueType::Int)}));

    d.push_back(descriptor(
        "image.gaussian_blur", "Gaussian Blur", "image.filter",
        "Gaussian blur (sigma radius)", "none",
        {frameIn(),
         port("sigma", "Sigma", ValueType::Float, false, true, 2.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.threshold", "Binary Threshold", "image.filter",
        "Binarize grayscale/luminance while preserving pixel format", "none",
        {frameIn(),
         port("threshold", "Threshold", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("max_value", "Max Value", ValueType::Float, false, true, 255.0,
              numSchema(1.0, 255.0)),
         port("mode", "Mode", ValueType::Enum, false, true, "binary",
              enumSchema({"binary", "binary_inv"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.clahe", "CLAHE Contrast Enhancement", "image.filter",
        "Contrast-limited adaptive histogram equalization (processed on luminance channel for color images)", "none",
        {frameIn(),
         port("clip_limit", "Clip Limit", ValueType::Float, false, true, 2.0,
              numSchema(0.1, 40.0), sliderUi(0.1)),
         port("tile_width", "Tile Grid Width", ValueType::Int, false, true, 8, intSchema(1, 64)),
         port("tile_height", "Tile Grid Height", ValueType::Int, false, true, 8, intSchema(1, 64))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.morphology", "Morphological Processing", "image.filter",
        "Erode/dilate/open/close", "none",
        {frameIn(),
         port("op", "Operation", ValueType::Enum, false, true, "open",
              enumSchema({"erode", "dilate", "open", "close"}), json{{"widget", "select"}}),
         port("kernel_size", "Kernel Size", ValueType::Int, false, true, 3, intSchema(1, 31)),
         port("iterations", "Iterations", ValueType::Int, false, true, 1, intSchema(1, 10))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.lut", "LUT Mapping", "image.color",
        "Map pixel values per channel with a 256-entry LUT (values is 256 integers 0..255)", "none",
        {frameIn(),
         port("values", "LUT Array", ValueType::Json, false, true, json::array(), json::object(),
              json{{"widget", "textarea"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.affine", "Affine Transform", "image.geometry",
        "Transform image by 2x3 affine matrix [a,b,tx,c,d,ty] and transform annotations/Mask", "transform",
        {frameIn(),
         port("matrix", "Affine Matrix [a,b,tx,c,d,ty]", ValueType::Json, false, true,
              json::array({1, 0, 0, 0, 1, 0}), json::object(),
              json{{"widget", "textarea"}}),
         port("width", "Target Width (0=original)", ValueType::Int, false, true, 0, intSchema(0, 16384)),
         port("height", "Target Height (0=original)", ValueType::Int, false, true, 0, intSchema(0, 16384)),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("border", "Border Mode", ValueType::Enum, false, true, "constant",
              enumSchema({"constant", "replicate", "reflect"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    // ---- source / sink ----------------------------------------------------
    d.push_back(descriptor(
        "source.test_pattern", "Synthetic Test Stream", "source",
        "Built-in dynamic test pattern stream", "none",
        {port("width", "Width", ValueType::Int, false, true, 640, intSchema(1, 8192)),
         port("height", "Height", ValueType::Int, false, true, 360, intSchema(1, 8192)),
         port("target_fps", "Target FPS", ValueType::Int, false, true, 15, intSchema(1, 120))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "source.video_or_rtsp", "RTSP / Video File Source", "source",
        "RTSP or local video file input", "none",
        {port("url", "RTSP / File Path", ValueType::String, false, true, ""),
         port("target_fps", "Sample FPS", ValueType::Int, false, true, 15, intSchema(1, 120))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "source.managed_stream", "Managed Video Stream", "source",
        "Subscribe to one or more video streams from MediaStreamHub", "none",
        {port("stream_id", "Stream ID", ValueType::String, false, true, ""),
         port("inputs", "Multi-stream Bindings [{name,stream_id}]", ValueType::Json, false, true,
              json::array(), json::object(), json{{"widget", "textarea"}})},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "sink.whip_preview", "Live Preview Output", "sink",
        "Live video and annotation preview output", "none",
        {port("frame", "Frame", ValueType::Frame, true, false),
         port("portal_url", "Portal URL (optional)", ValueType::String, false, true, "")},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "sink.event", "Event Output", "sink",
        "Event Dispatch Sink", "none",
        {port("frame", "Frame", ValueType::Frame, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- vision cascade primitives ----------------------------------------
    d.push_back(descriptor(
        "vision.extract_detections", "Extract Detections", "vision.cascade",
        "Extract typed Detections from frame annotations with optional score/label filtering", "none",
        {frameIn(),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, "")},
        {outPort("detections", "Detections", ValueType::Detections),
         outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "vision.filter_detections", "Filter Detections", "vision.cascade",
        "Filter Detections by confidence, class labels, and top-K limit", "none",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.25,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, ""),
         port("max_detections", "Max Detections", ValueType::Int, false, true, 100,
              intSchema(1, 1000))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Detections", ValueType::Detections)}));

    d.push_back(descriptor(
        "vision.crop_by_detections", "Crop By Detections", "vision.cascade",
        "Crop detection ROIs into a FrameBatch preserving inverse coordinate transforms", "transform",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("padding", "Padding Ratio", ValueType::Float, false, true, 0.1,
              numSchema(0.0, 2.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, ""),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("max_crops", "Max Crops", ValueType::Int, false, true, 32,
              intSchema(1, 256)),
         port("min_size", "Min Crop Size (px)", ValueType::Int, false, true, 4,
              intSchema(1, 4096))},
        {outPort("crops", "Crops", ValueType::FrameBatch),
         outPort("detections", "Detections", ValueType::Detections),
         outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "vision.merge_attributes", "Merge Batch Attributes", "vision.cascade",
        "Merge secondary inference outputs from a FrameBatch back into parent detections", "none",
        {frameIn(),
         port("batch", "Processed Crops", ValueType::FrameBatch, true, false),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("attribute_key", "Attribute Key", ValueType::String, false, true, "sub_attributes"),
         port("merge_sub_detections", "Merge Sub-Detections", ValueType::Bool, false, true, true),
         port("replace_label", "Replace Parent Label", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Detections", ValueType::Detections)}));

    d.push_back(descriptor(
        "flow.async_trigger", "Async Slow-Path Trigger", "logic",
        "Non-blocking async trigger for slow models (SAM/VLM/3D); fast path never blocks and reuses latest cached result",
        "none",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("trigger_condition", "Trigger Condition", ValueType::String, false, true, "interval"),
         port("min_interval_ms", "Min Interval (ms)", ValueType::Int, false, true, 1000, 0, 3600000),
         port("ttl_ms", "Result TTL (ms)", ValueType::Int, false, true, 5000, 0, 3600000),
         port("simulate_delay_ms", "Async Delay (ms)", ValueType::Int, false, true, 0, 0, 60000),
         port("target_op", "Target Builtin Op", ValueType::String, false, true, "")},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Async Detections", ValueType::Detections),
         outPort("status", "Trigger Status", ValueType::String)}));

    return d;
}


} // namespace framedag_engine::typed_graph::detail
