#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Generate valid minimal ONNX (IR v8, opset 17) test models without external pip deps.

Produces:
  1. test_yolo.onnx: input images [1,3,64,64] -> output dets [1,2,6] (x1,y1,x2,y2,score,cls)
     Uses Constant node so ONNX Runtime runs real graph execution deterministically offline.
  2. test_cls.onnx:  input images [1,3,32,32] -> output logits [1,2] via ReduceMean + Add.
"""
from __future__ import annotations

import os
import struct
import sys


def _varint(val: int) -> bytes:
    out = bytearray()
    while True:
        b = val & 0x7F
        val >>= 7
        if val:
            out.append(b | 0x80)
        else:
            out.append(b)
            break
    return bytes(out)


def _tag(field: int, wire: int) -> bytes:
    return _varint((field << 3) | wire)


def _bytes_field(field: int, data: bytes) -> bytes:
    return _tag(field, 2) + _varint(len(data)) + data


def _str_field(field: int, s: str) -> bytes:
    return _bytes_field(field, s.encode("utf-8"))


def _int_field(field: int, val: int) -> bytes:
    return _tag(field, 0) + _varint(val)


def _tensor_shape_proto(dims: list[int]) -> bytes:
    out = b""
    for d in dims:
        dim_proto = _int_field(1, d)  # dim_value = 1
        out += _bytes_field(1, dim_proto)  # dim = 1
    return out


def _value_info_proto(name: str, elem_type: int, dims: list[int]) -> bytes:
    t_type = _int_field(1, elem_type) + _bytes_field(2, _tensor_shape_proto(dims))
    type_proto = _bytes_field(1, t_type)
    return _str_field(1, name) + _bytes_field(2, type_proto)


def _float_tensor_proto(name: str, dims: list[int], values: list[float]) -> bytes:
    out = b""
    for d in dims:
        out += _int_field(1, d)
    out += _int_field(2, 1)  # FLOAT = 1
    out += _str_field(8, name)
    raw = struct.pack("<" + "f" * len(values), *values)
    out += _bytes_field(9, raw)  # raw_data = 9
    return out


def _attr_tensor(name: str, tensor_bytes: bytes) -> bytes:
    # AttributeProto: name=1, t=5, type=20 (TENSOR=4)
    return _str_field(1, name) + _bytes_field(5, tensor_bytes) + _int_field(20, 4)


def _attr_ints(name: str, vals: list[int]) -> bytes:
    out = _str_field(1, name) + _int_field(20, 7)  # INTS = 7
    for v in vals:
        out += _int_field(8, v)
    return out


def _attr_int(name: str, val: int) -> bytes:
    return _str_field(1, name) + _int_field(20, 2) + _int_field(3, val)  # INT = 2


def _node_proto(inputs: list[str], outputs: list[str], name: str, op_type: str, attrs: list[bytes]) -> bytes:
    out = b""
    for i in inputs:
        out += _str_field(1, i)
    for o in outputs:
        out += _str_field(2, o)
    out += _str_field(3, name)
    out += _str_field(4, op_type)
    for a in attrs:
        out += _bytes_field(5, a)
    return out


def _model_proto(graph_bytes: bytes, opset_ver: int = 17) -> bytes:
    opset = _int_field(2, opset_ver)  # version = 2, domain default ""
    return (
        _int_field(1, 8)  # ir_version = 8
        + _str_field(2, "framedag-test-gen")
        + _bytes_field(7, graph_bytes)
        + _bytes_field(8, opset)
    )


def build_test_yolo(path: str) -> None:
    # Output [1, 2, 6]: two detections (x1, y1, x2, y2, score, class_id)
    det_vals = [
        8.0, 10.0, 40.0, 44.0, 0.88, 0.0,
        20.0, 18.0, 52.0, 50.0, 0.48, 1.0,  # mid-confidence for hard-example collector
    ]
    t = _float_tensor_proto("const_dets", [1, 2, 6], det_vals)
    # Shape input unused directly; output constant detections via Constant node
    node = _node_proto([], ["detections"], "det_const", "Constant", [_attr_tensor("value", t)])
    inp = _value_info_proto("images", 1, [1, 3, 64, 64])
    out = _value_info_proto("detections", 1, [1, 2, 6])
    graph = (
        _bytes_field(1, node)
        + _str_field(2, "test_yolo_graph")
        + _bytes_field(11, inp)
        + _bytes_field(12, out)
    )
    with open(path, "wb") as f:
        f.write(_model_proto(graph))


def build_test_cls(path: str) -> None:
    # ReduceMean over [1, 3, 32, 32] axes=[2,3] -> [1, 3] -> Slice to [1, 2]
    rm_node = _node_proto(
        ["images"], ["ch_mean"], "reduce", "ReduceMean",
        [_attr_ints("axes", [2, 3]), _attr_int("keepdims", 0)],
    )
    bias = _float_tensor_proto("bias", [1, 3], [0.1, 0.8, 0.2])
    add_node = _node_proto(["ch_mean", "bias"], ["logits"], "add_bias", "Add", [])
    inp = _value_info_proto("images", 1, [1, 3, 32, 32])
    out = _value_info_proto("logits", 1, [1, 3])
    graph = (
        _bytes_field(1, rm_node)
        + _bytes_field(1, add_node)
        + _str_field(2, "test_cls_graph")
        + _bytes_field(5, bias)
        + _bytes_field(11, inp)
        + _bytes_field(12, out)
    )
    with open(path, "wb") as f:
        f.write(_model_proto(graph))


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "."
    os.makedirs(out_dir, exist_ok=True)
    build_test_yolo(os.path.join(out_dir, "test_yolo.onnx"))
    build_test_cls(os.path.join(out_dir, "test_cls.onnx"))
    print(f"Generated test_yolo.onnx and test_cls.onnx in {out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
