"""Convert a float32 RIFE ONNX model to pure float16 for fast DirectML execution.

Usage:
    python convert_rife_fp16.py <input_fp32.onnx> <output_fp16.onnx>
"""

import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) != 3:
        print("Usage: python convert_rife_fp16.py <input.onnx> <output_fp16.onnx>")
        return 1

    src = Path(sys.argv[1])
    dst = Path(sys.argv[2])

    try:
        import numpy as np
        import onnx
        from onnx import TensorProto, helper, numpy_helper
        from onnxconverter_common import float16
    except ImportError:
        print(
            "Skipping FP16 conversion: install 'onnx', 'numpy', and 'onnxconverter-common' "
            "(pip install onnx numpy onnxconverter-common). ScreenDoor also runs the FP32 model directly."
        )
        return 0

    print(f"Loading {src}...")
    model = onnx.load(str(src))

    # Collect constants that ONNX Opset 17 strictly requires to remain float32:
    # - Resize `roi` (input 1) and `scales` (input 2)
    # - Range `start`, `limit`, `delta` (inputs 0, 1, 2)
    fp32_required_inputs = set()
    for node in model.graph.node:
        if node.op_type == "Resize":
            for idx in (1, 2):
                if idx < len(node.input) and node.input[idx]:
                    fp32_required_inputs.add(node.input[idx])
        elif node.op_type == "Range":
            for inp in node.input:
                if inp:
                    fp32_required_inputs.add(inp)

    orig_const_arrays = {}
    for node in model.graph.node:
        if node.op_type == "Constant" and len(node.output) == 1 and node.output[0] in fp32_required_inputs:
            for attr in node.attribute:
                if attr.name == "value":
                    orig_const_arrays[node.output[0]] = numpy_helper.to_array(attr.t).astype(np.float32)

    # Convert model to FP16 keeping Range in FP32
    model_fp16 = float16.convert_float_to_float16(
        model,
        keep_io_types=False,
        disable_shape_infer=True,
        op_block_list=["Range", "NonMaxSuppression", "TopK"],
    )

    # Restore Resize `scales` / `roi` constants to float32 so DirectML runs FP16 Resize natively
    for node in model_fp16.graph.node:
        if node.op_type == "Constant" and len(node.output) == 1 and node.output[0] in orig_const_arrays:
            arr = orig_const_arrays[node.output[0]]
            for attr in node.attribute:
                if attr.name == "value":
                    attr.t.CopyFrom(numpy_helper.from_array(arr, name=attr.t.name))

    # Any Cast(to=FLOAT) that does NOT feed Range (e.g. shape dim -> Sub in GridSample coord norm)
    # should cast directly to FLOAT16 so downstream FP16 Sub/Div/GridSample ops match cleanly.
    range_inputs = set()
    for node in model_fp16.graph.node:
        if node.op_type == "Range":
            for inp in node.input:
                if inp:
                    range_inputs.add(inp)

    for node in model_fp16.graph.node:
        if node.op_type == "Cast" and not any(o in range_inputs for o in node.output):
            for attr in node.attribute:
                if attr.name == "to" and attr.i == TensorProto.FLOAT:
                    attr.i = TensorProto.FLOAT16

    # Cast each float32 Range output to float16 so downstream Add/Div/GridSample ops are pure FP16
    new_nodes = []
    range_remap = {}
    for node in model_fp16.graph.node:
        for i, inp in enumerate(node.input):
            if inp in range_remap:
                node.input[i] = range_remap[inp]
        new_nodes.append(node)
        if node.op_type == "Range" and len(node.output) == 1:
            orig_out = node.output[0]
            fp16_out = orig_out + "_fp16"
            cast_node = helper.make_node(
                "Cast",
                inputs=[orig_out],
                outputs=[fp16_out],
                name=node.name + "_to_fp16",
                to=TensorProto.FLOAT16,
            )
            new_nodes.append(cast_node)
            range_remap[orig_out] = fp16_out
    del model_fp16.graph.node[:]
    model_fp16.graph.node.extend(new_nodes)

    # Strict shape + type verification!
    model_fp16 = onnx.shape_inference.infer_shapes(model_fp16, check_type=True, strict_mode=True)
    onnx.checker.check_model(model_fp16)
    onnx.save(model_fp16, str(dst))
    print(f"Saved strictly validated FP16 DirectML model to {dst} ({dst.stat().st_size / (1024 * 1024):.2f} MB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
