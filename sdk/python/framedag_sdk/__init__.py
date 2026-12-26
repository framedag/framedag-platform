# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""FrameDAG Python Plugin & Training SDK."""

from .training import (
    DatasetSample,
    DatasetView,
    ExportArtifact,
    PreprocessContract,
    build_model_result,
)

_SDK_EXPORTS = {
    "OUTPUT_IMAGE_KEY",
    "AudioView",
    "BaseOperator",
    "FrameView",
    "InputView",
    "ModelRef",
    "OperatorContext",
    "Param",
    "emit_event",
    "get_operator",
    "get_operator_descriptor",
    "list_operator_descriptors",
    "list_operators",
    "make_event",
    "operator",
    "with_image",
}


def __getattr__(name: str):
    if name in _SDK_EXPORTS:
        from . import sdk

        return getattr(sdk, name)
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


__all__ = [
    "OUTPUT_IMAGE_KEY",
    "AudioView",
    "BaseOperator",
    "DatasetSample",
    "DatasetView",
    "ExportArtifact",
    "FrameView",
    "InputView",
    "ModelRef",
    "OperatorContext",
    "Param",
    "PreprocessContract",
    "build_model_result",
    "emit_event",
    "get_operator",
    "get_operator_descriptor",
    "list_operator_descriptors",
    "list_operators",
    "make_event",
    "operator",
    "with_image",
]
