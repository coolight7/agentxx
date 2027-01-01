#!/usr/bin/env python3
"""把 PaddleOCR 系列的 ONNX 模型转成 agentxx ggml 引擎用的 GGUF。

转换产物是一个 GGUF 文件，里面有两类内容：
- 模型权重：F32 张量，名字沿用 ONNX 里的权重名；卷积权重保持 ONNX 布局
  （ggml 的卷积核正好是 [KW, KH, IC, OC]，与 ONNX 的 [OC, IC, KH, KW] 在
  内存里就是同一个数组），MatMul 的权重转成 ggml 需要的 [K, N]（numpy 的
  形状是 [N, K]，也就是 ONNX 权重的转置）；
- 图程序元数据（`agentxx.paddle_ocr.program`）：把 ONNX 图整理成一串指令
  （去掉 Identity、折叠 常量/BN/GELU……），由运行时的解释器执行。

整型常量（形状计算用的数组等）放在图程序的 JSON 里，浮点常量与权重一样
存成 GGUF 张量，这样运行时统一按“浮点值来自 ggml 张量、整型值在宿主机上
求值”处理。

用法：
    python convert_paddle_ocr_to_gguf.py --kind det --model det/inference.onnx --out det.gguf
    python convert_paddle_ocr_to_gguf.py --kind rec --model rec/inference.onnx \
        --chars rec/keys.txt --out rec.gguf
    python convert_paddle_ocr_to_gguf.py --kind table --model table/inference.onnx \
        --yaml table/inference.yml --out table.gguf
"""
from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys

import numpy as np
import onnx
from onnx import numpy_helper

GGML_TYPE_F32 = 0

# GGUF 的 metadata value 类型编号
GGUF_UINT32 = 4
GGUF_INT32 = 5
GGUF_FLOAT32 = 6
GGUF_BOOL = 7
GGUF_STRING = 8
GGUF_ARRAY = 9
GGUF_UINT64 = 10
GGUF_INT64 = 11

GGUF_ALIGNMENT = 32

# 版面模型的标签顺序（PP-DocLayout_plus-L）
LAYOUT_LABELS = [
    "paragraph_title", "image", "text", "number", "abstract", "content",
    "figure_title", "formula", "table", "reference", "doc_title", "footnote",
    "header", "algorithm", "footer", "seal", "chart", "formula_number",
    "aside_text", "reference_content",
]


# ---------------------------------------------------------------------------
# GGUF 写入（只写本插件需要的类型）
# ---------------------------------------------------------------------------

def _write_string(buf: bytearray, text: str) -> None:
    data = text.encode("utf-8")
    buf += struct.pack("<Q", len(data))
    buf += data


def _write_value(buf: bytearray, value) -> int:
    """写一个 metadata value，返回它的类型编号；数组的元素类型按内容决定。"""
    if isinstance(value, bool):
        buf += struct.pack("<B", 1 if value else 0)
        return GGUF_BOOL
    if isinstance(value, int):
        if value >= 0:
            buf += struct.pack("<I", value)
            return GGUF_UINT32
        buf += struct.pack("<i", value)
        return GGUF_INT32
    if isinstance(value, float):
        buf += struct.pack("<f", value)
        return GGUF_FLOAT32
    if isinstance(value, str):
        _write_string(buf, value)
        return GGUF_STRING
    if isinstance(value, (list, tuple)):
        if len(value) == 0:
            buf += struct.pack("<IQ", GGUF_UINT32, 0)
            return GGUF_ARRAY
        if all(isinstance(v, str) for v in value):
            buf += struct.pack("<IQ", GGUF_STRING, len(value))
            for v in value:
                _write_string(buf, v)
            return GGUF_ARRAY
        if all(isinstance(v, int) for v in value):
            buf += struct.pack("<IQ", GGUF_UINT32, len(value))
            for v in value:
                buf += struct.pack("<I", v)
            return GGUF_ARRAY
        if all(isinstance(v, float) for v in value):
            buf += struct.pack("<IQ", GGUF_FLOAT32, len(value))
            for v in value:
                buf += struct.pack("<f", v)
            return GGUF_ARRAY
        raise TypeError("unsupported mixed array metadata: %r" % (value,))
    raise TypeError("unsupported metadata value: %r" % (value,))


def write_gguf(path: str, metas: dict, tensors: dict) -> None:
    """写 GGUF v3：键按字典序排列（读取端按顺序二分查找）。"""
    names = sorted(tensors.keys())
    meta_items = sorted(metas.items(), key=lambda kv: kv[0].encode("utf-8"))

    head = bytearray()
    head += b"GGUF"
    head += struct.pack("<I", 3)
    head += struct.pack("<Q", len(names))
    head += struct.pack("<Q", len(meta_items))

    for key, value in meta_items:
        _write_string(head, key)
        if isinstance(value, bool):
            value_type = GGUF_BOOL
            head += struct.pack("<I", value_type)
            _write_value(head, value)
        elif isinstance(value, int):
            # 大整数用 UINT64 表示（例如版本以外的数值）
            if 0 <= value <= 0xFFFFFFFF:
                head += struct.pack("<I", GGUF_UINT32)
                head += struct.pack("<I", value)
            else:
                head += struct.pack("<I", GGUF_UINT64)
                head += struct.pack("<Q", value)
        elif isinstance(value, float):
            head += struct.pack("<I", GGUF_FLOAT32)
            head += struct.pack("<f", value)
        elif isinstance(value, str):
            head += struct.pack("<I", GGUF_STRING)
            _write_string(head, value)
        elif isinstance(value, list):
            head += struct.pack("<I", GGUF_ARRAY)
            _write_value(head, value)
        else:
            raise TypeError("unsupported metadata value for %s: %r" % (key, value))

    # 先算好每个张量的数据偏移（按 GGUF_ALIGNMENT 对齐）
    offsets = {}
    cursor = 0
    for name in names:
        arr = tensors[name]
        offsets[name] = cursor
        cursor += arr.nbytes
        cursor = (cursor + GGUF_ALIGNMENT - 1) // GGUF_ALIGNMENT * GGUF_ALIGNMENT

    for name in names:
        arr = tensors[name]
        _write_string(head, name)
        dims = list(reversed(arr.shape))
        head += struct.pack("<I", len(dims))
        for d in dims:
            head += struct.pack("<Q", d)
        head += struct.pack("<I", GGML_TYPE_F32)
        head += struct.pack("<Q", offsets[name])

    while len(head) % GGUF_ALIGNMENT != 0:
        head += b"\x00"

    with open(path, "wb") as f:
        f.write(head)
        written = 0
        for name in names:
            arr = tensors[name]
            data = np.ascontiguousarray(arr, dtype="<f4").tobytes()
            f.write(data)
            written += len(data)
            pad = offsets[name] + len(data)
            pad = (pad + GGUF_ALIGNMENT - 1) // GGUF_ALIGNMENT * GGUF_ALIGNMENT
            f.write(b"\x00" * (pad - offsets[name] - len(data)))
            written = pad


# ---------------------------------------------------------------------------
# 读取 inference.yml 里的字典（只处理 model_yaml.cpp 支持的那种简单结构）
# ---------------------------------------------------------------------------

def read_yaml_chars(path: str):
    """读 inference.yml 里的 PostProcess.character_dict 与 merge_no_span_structure。"""
    chars = []
    merge_no_span = True
    with open(path, "r", encoding="utf-8") as f:
        lines = f.read().splitlines()
    section = None          # 当前所在的 PostProcess 子键
    in_post = False
    in_dict = False
    dict_indent = 0
    for raw in lines:
        line = raw.replace("\t", "    ")
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indent == 0:
            in_post = stripped.startswith("PostProcess:")
            in_dict = False
            continue
        if not in_post:
            # merge_no_span_structure 可能在顶层也可能在 PostProcess 里
            if stripped.startswith("merge_no_span_structure:"):
                value = stripped.split(":", 1)[1].strip().lower()
                merge_no_span = value in ("true", "1", "yes")
            continue
        if in_dict:
            # 列表项可以和 character_dict 同缩进（PaddleOCR 的 yaml 就是这种写法）
            if stripped.startswith("- ") and indent >= dict_indent:
                text = stripped[2:]
                if len(text) >= 2 and text[0] in ("'", '"') and text[-1] == text[0]:
                    text = text[1:-1].replace("''", "'")
                elif text in ("null", "~"):
                    text = ""
                # PyYAML 风格的双引号转义只处理常见的
                text = (text.replace("\\n", "\n").replace("\\t", "\t")
                            .replace('\\"', '"').replace("\\\\", "\\"))
                chars.append(text)
                continue
            in_dict = False
            # 列表结束: 这一行可能还是 PostProcess 里的键, 继续往下判断
        if stripped.startswith("character_dict:"):
            in_dict = True
            dict_indent = indent
            continue
        if stripped.startswith("merge_no_span_structure:"):
            value = stripped.split(":", 1)[1].strip().lower()
            merge_no_span = value in ("true", "1", "yes")
    return chars, merge_no_span


def build_table_dict(chars, merge_no_span):
    """与 table_codec.cpp 的 buildTableDict 一致。"""
    chars = list(chars)
    if merge_no_span:
        if "<td></td>" not in chars:
            chars.append("<td></td>")
        chars = [c for c in chars if c != "<td>"]
    return ["sos"] + chars + ["eos"]


# ---------------------------------------------------------------------------
# 图转换
# ---------------------------------------------------------------------------

def _np_kind(arr: np.ndarray) -> str:
    if arr.dtype.kind == "f":
        return "float"
    if arr.dtype.kind in ("i", "u"):
        return "int"
    if arr.dtype.kind == "b":
        return "bool"
    raise TypeError("unsupported array dtype %s" % arr.dtype)


def _nested_list(arr: np.ndarray):
    """把数组转成嵌套 list（保留形状，标量返回数字）。"""
    if arr.ndim == 0:
        return int(arr.item())
    return [(_nested_list(x) if isinstance(x, np.ndarray) else int(x)) for x in arr]


def _as_int_list(arr: np.ndarray):
    return [int(v) for v in np.asarray(arr).reshape(-1).tolist()]


class Converter:
    def __init__(self, graph, kind: str):
        self.graph = graph
        self.kind = kind
        self.init = {}
        for t in graph.initializer:
            self.init[t.name] = numpy_helper.to_array(t)
        self.alias = {}          # 被去掉的节点输出 -> 规范名
        self.producer = {}       # 原图里每个值的生产节点
        self.weights = {}        # GGUF 浮点张量: name -> np.ndarray
        self.iconsts = {}        # JSON 整型常量: name -> nested list
        self.ops = []
        self.gen = 0
        self.consumed = set()    # 被融合的节点（下标）
        self.node_index = {}
        self.float_const_names = {}   # (形状, 字节) -> 张量名（去重用）
        self.bn_count = 0
        # 浮点 initializer 直接进权重表；整型 initializer 进整型常量表（空数组除外）
        self.empty_inits = set()   # 空 initializer 的名字：等于没给这个输入
        for name, arr in self.init.items():
            if arr.size == 0:
                self.empty_inits.add(name)
                # 整型的空数组是真实的常量值（例如把张量 reshape 成标量时的空形状），
                # 浮点的空数组只是没给这个输入（例如 Resize 的 scales）
                if _np_kind(arr) != "float":
                    self.iconsts[name] = []
                continue
            if _np_kind(arr) == "float":
                self.weights[name] = np.asarray(arr, dtype=np.float32)
            else:
                self.iconsts[name] = _nested_list(np.asarray(arr, dtype=np.int64))

    # ---- 小工具 ----
    def fresh(self, prefix: str) -> str:
        self.gen += 1
        return "%s.%d" % (prefix, self.gen)

    def resolve(self, name: str) -> str:
        while name in self.alias:
            name = self.alias[name]
        return name

    def given(self, name: str) -> bool:
        """这个输入是不是真的给了值：空名字与空 initializer 都算没给"""
        return bool(name) and name not in self.empty_inits

    def emit(self, op: str, inputs, outputs, **attrs) -> None:
        item = {"op": op, "in": [self.resolve(x) for x in inputs], "out": list(outputs)}
        for k, v in attrs.items():
            if v is not None:
                item[k] = v
        self.ops.append(item)

    def add_weight(self, name: str, arr: np.ndarray) -> str:
        arr = np.asarray(arr, dtype=np.float32)
        self.weights[name] = arr
        return name

    def float_const(self, np_value: np.ndarray) -> str:
        """浮点常量：按值去重后放进权重表（名字以 const. 开头）。"""
        arr = np.asarray(np_value, dtype=np.float32)
        key = (arr.shape, arr.tobytes())
        if key in self.float_const_names:
            return self.float_const_names[key]
        name = self.fresh("const.f")
        self.weights[name] = arr
        self.float_const_names[key] = name
        return name

    def int_const(self, arr: np.ndarray) -> str:
        arr = np.asarray(arr, dtype=np.int64)
        name = self.fresh("const.i")
        self.iconsts[name] = _nested_list(arr)
        return name

    # ---- 常量判定 ----
    def const_value(self, name: str):
        """name 是常量则返回 numpy 数组，否则返回 None。"""
        name = self.resolve(name)
        if name in self.weights:
            return self.weights[name]
        if name in self.iconsts:
            return np.asarray(self.iconsts[name], dtype=np.int64)
        return None

    def is_float_const(self, name: str) -> bool:
        arr = self.const_value(name)
        return arr is not None and _np_kind(arr) == "float"

    # ---- 输入操作数整理 ----
    def float_operand(self, name: str) -> str:
        """浮点值/常量名 -> 运行时的值名（浮点常量已经是权重表里的张量）。"""
        name = self.resolve(name)
        arr = self.const_value(name)
        if arr is not None and _np_kind(arr) != "float":
            raise ValueError("expected float operand but got int constant: %s" % name)
        if arr is not None and arr.size == 0:
            raise ValueError("empty float constant used as an operand: %s" % name)
        return name

    def int_operand(self, name: str) -> str:
        """整型值/常量名 -> 运行时的值名（整型常量放进 JSON 的 iconsts）。"""
        name = self.resolve(name)
        arr = self.const_value(name)
        if arr is None:
            return name
        if name not in self.iconsts:
            self.iconsts[name] = _nested_list(np.asarray(arr, dtype=np.int64))
        return name

    # ---- 融合检测 ----
    def prepare(self):
        for i, node in enumerate(self.graph.node):
            self.node_index[i] = node
            for o in node.output:
                if o:
                    self.producer[o] = i

    def prod(self, name: str):
        idx = self.producer.get(name)
        if idx is None:
            return None
        return self.graph.node[idx]

    def scalar_const(self, name: str):
        arr = self.const_value(name)
        if arr is None or arr.size != 1:
            return None
        return float(arr.reshape(-1)[0])

    def find_gelu(self, idx: int):
        """识别 GELU（erf 版本）链的最后一个 Mul，返回输入值名或 None。"""
        node = self.graph.node[idx]
        if node.op_type != "Mul":
            return None
        if len(node.input) != 2 or len(node.output) != 1:
            return None
        a, b = node.input
        half = None
        inner = None
        for left, right in ((a, b), (b, a)):
            if self.scalar_const(left) == 0.5 and not (self.scalar_const(right) == 0.5):
                half, inner = left, right
                break
        if half is None:
            return None
        m = self.prod(inner)
        if m is None or m.op_type != "Mul" or len(m.input) != 2:
            return None
        # Mul(x, Add(1, Erf(Div(x, sqrt2))))，两个操作数顺序不限
        x_name = None
        chain = None
        for cand_add, cand_x in ((m.input[0], m.input[1]), (m.input[1], m.input[0])):
            add = self.prod(cand_add)
            if add is None or add.op_type != "Add" or len(add.input) != 2:
                continue
            erf_side = None
            for one, other in ((add.input[0], add.input[1]), (add.input[1], add.input[0])):
                if self.scalar_const(one) == 1.0:
                    erf_side = other
                    break
            if erf_side is None:
                continue
            found = self.erf_chain(erf_side)
            if found is None or self.resolve(found[0]) != self.resolve(cand_x):
                continue
            x_name = cand_x
            chain = (cand_add, erf_side, found[2])
            break
        if x_name is None:
            return None
        # 记录融合：跳过链上的除根节点以外的所有节点
        self.consumed.add(self._index_of(m))
        for value_name in chain:
            node = self.prod(value_name)
            if node is not None:
                self.consumed.add(self._index_of(node))
        return self.resolve(x_name)

    def _index_of(self, node) -> int:
        for i, n in enumerate(self.graph.node):
            if n is node:
                return i
        raise KeyError("node not found")

    def erf_chain(self, name: str):
        """name 是 Erf(Div(x, sqrt2)) 的输出时返回 (x, erf 输出名, div 输出名)，否则 None。"""
        node = self.prod(name)
        if node is None or node.op_type != "Erf" or len(node.input) != 1:
            return None
        div_out = node.input[0]
        div = self.prod(div_out)
        if div is None or div.op_type != "Div" or len(div.input) != 2:
            return None
        for left, right in ((div.input[0], div.input[1]), (div.input[1], div.input[0])):
            v = self.scalar_const(right)
            if v is not None and abs(v - math.sqrt(2.0)) < 1e-4:
                return (left, name, div_out)
        return None

    # ---- 各算子 ----
    def conv_attrs(self, node, conv_transpose=False):
        attrs = {}
        for a in node.attribute:
            if a.name == "dilations":
                attrs["dilations"] = list(a.ints)
            elif a.name == "strides":
                attrs["strides"] = list(a.ints)
            elif a.name == "pads":
                attrs["pads"] = list(a.ints)
            elif a.name == "auto_pad":
                attrs["auto_pad"] = a.s.decode()
            elif a.name == "group":
                attrs["group"] = a.i
            elif a.name == "kernel_shape":
                attrs["kernel"] = list(a.ints)
        attrs.setdefault("strides", [1, 1])
        attrs.setdefault("dilations", [1, 1])
        if attrs.get("auto_pad") in (None, "NOTSET", ""):
            attrs.pop("auto_pad", None)
            attrs.setdefault("pads", [0, 0, 0, 0])
        else:
            attrs.pop("pads", None)
        attrs.setdefault("group", 1)
        return attrs

    def convert_node(self, idx: int, node):
        op = node.op_type
        ins = list(node.input)
        outs = list(node.output)
        if op in ("Identity", "Dropout"):
            self.alias[outs[0]] = self.resolve(ins[0])
            return
        if op == "Constant":
            self.convert_constant(node)
            return
        if op == "BatchNormalization":
            self.convert_bn(node)
            return
        if op == "Conv":
            w = self.resolve(ins[1])
            arr = self.const_value(w)
            if arr is None:
                raise ValueError("Conv weight is not constant: %s" % w)
            self.add_weight(w, arr)
            args = [self.float_operand(ins[0]), w]
            if len(ins) > 2 and self.given(ins[2]):
                bias = self.const_value(ins[2])
                if bias is None:
                    raise ValueError("Conv bias is not constant")
                bias = np.asarray(bias, dtype=np.float32).reshape(1, -1, 1, 1)
                bname = self.add_weight(w + ".bias", bias)
                args.append(bname)
            self.emit("conv", args, outs[:1], **self.conv_attrs(node))
            return
        if op == "ConvTranspose":
            w = self.resolve(ins[1])
            arr = self.const_value(w)
            if arr is None:
                raise ValueError("ConvTranspose weight is not constant")
            self.add_weight(w, arr)
            args = [self.float_operand(ins[0]), w]
            if len(ins) > 2 and self.given(ins[2]):
                bias = self.const_value(ins[2])
                if bias is None:
                    raise ValueError("ConvTranspose bias is not constant")
                bias = np.asarray(bias, dtype=np.float32).reshape(1, -1, 1, 1)
                args.append(self.add_weight(w + ".bias", bias))
            self.emit("conv_transpose", args, outs[:1], **self.conv_attrs(node, True))
            return
        if op == "MatMul":
            a, b = ins
            bconst = self.const_value(b)
            aconst = self.const_value(a)
            if bconst is not None and aconst is None:
                arr = np.asarray(bconst, dtype=np.float32)
                kname = self.add_weight(b + ".t", np.ascontiguousarray(arr.T))
                self.emit("matmul", [self.float_operand(a), kname], outs[:1])
                return
            if aconst is not None and bconst is None:
                arr = np.asarray(aconst, dtype=np.float32)
                kname = self.add_weight(a + ".t", np.ascontiguousarray(arr.T))
                self.emit("matmul", [self.float_operand(b), kname], outs[:1], swap=True)
                return
            self.emit("matmul", [self.float_operand(a), self.float_operand(b)], outs[:1])
            return
        if op == "Add":
            self.binary("add", ins, outs, node)
            return
        if op == "Sub":
            self.binary("sub", ins, outs, node)
            return
        if op == "Mul":
            self.binary("mul", ins, outs, node)
            return
        if op == "Div":
            self.binary("div", ins, outs, node)
            return
        if op == "Pow":
            base, exp = ins
            ev = self.scalar_const(exp)
            if ev is None:
                self.emit("pow", [self.float_operand(base), self.float_operand(exp)], outs[:1])
                return
            if abs(ev - 2.0) < 1e-6:
                self.emit("sqr", [self.float_operand(base)], outs[:1])
            elif abs(ev - 0.5) < 1e-6:
                self.emit("sqrt", [self.float_operand(base)], outs[:1])
            elif abs(ev - 1.0) < 1e-6:
                self.alias[outs[0]] = self.resolve(base)
            else:
                raise ValueError("unsupported Pow exponent %s" % ev)
            return
        if op in ("Sqrt", "Exp", "Log", "Abs", "Neg", "Floor", "Relu", "Sigmoid",
                  "Tanh", "Erf", "Silu", "Ceil"):
            self.emit(op.lower(), [self.float_operand(ins[0])], outs[:1])
            return
        if op == "HardSigmoid":
            alpha = 0.2
            beta = 0.5
            for a in node.attribute:
                if a.name == "alpha":
                    alpha = a.f
                elif a.name == "beta":
                    beta = a.f
            self.emit("hard_sigmoid", [self.float_operand(ins[0])], outs[:1],
                      alpha=alpha, beta=beta)
            return
        if op == "HardSwish":
            self.emit("hard_swish", [self.float_operand(ins[0])], outs[:1])
            return
        if op == "PRelu":
            slope = ins[1]
            arr = self.const_value(slope)
            if arr is None:
                raise ValueError("PRelu slope is not constant")
            arr = np.asarray(arr, dtype=np.float32)
            if arr.ndim == 1:
                # Paddle 的 PRelu 斜率按通道给：补成 [1, C, 1, 1]
                arr = arr.reshape(1, -1, 1, 1)
            name = self.add_weight(self.resolve(slope) + ".prelu", arr)
            self.emit("prelu", [self.float_operand(ins[0]), name], outs[:1])
            return
        if op == "Clip":
            lo = None
            hi = None
            if len(ins) > 1 and self.given(ins[1]):
                lo = self.scalar_const(ins[1])
                if lo is None:
                    raise ValueError("Clip min is not constant")
            if len(ins) > 2 and self.given(ins[2]):
                hi = self.scalar_const(ins[2])
                if hi is None:
                    raise ValueError("Clip max is not constant")
            for a in node.attribute:
                if a.name == "min":
                    lo = a.f
                elif a.name == "max":
                    hi = a.f
            self.emit("clip", [self.float_operand(ins[0])], outs[:1], min=lo, max=hi)
            return
        if op == "Softmax":
            axis = -1
            for a in node.attribute:
                if a.name == "axis":
                    axis = a.i
            self.emit("softmax", [self.float_operand(ins[0])], outs[:1], axis=axis)
            return
        if op in ("ReduceMean", "ReduceMax", "ReduceSum", "ReduceMin", "ReduceProd"):
            axes = None
            keepdims = 1
            for a in node.attribute:
                if a.name == "axes":
                    axes = list(a.ints)
                elif a.name == "keepdims":
                    keepdims = a.i
            if len(ins) > 1 and self.given(ins[1]):
                # opset 13+ 的 axes 是输入
                axes = _as_int_list(self.const_value(ins[1]))
            if axes is None:
                raise ValueError("%s without axes attribute" % op)
            name = {"ReduceMean": "reduce_mean", "ReduceMax": "reduce_max",
                    "ReduceSum": "reduce_sum", "ReduceMin": "reduce_min",
                    "ReduceProd": "reduce_prod"}[op]
            self.emit(name, [self.float_operand(ins[0])], outs[:1],
                      axes=[int(v) for v in axes], keepdims=int(keepdims))
            return
        if op == "GlobalAveragePool":
            self.emit("reduce_mean", [self.float_operand(ins[0])], outs[:1],
                      axes=[2, 3], keepdims=1)
            return
        if op in ("MaxPool", "AveragePool"):
            attrs = {}
            for a in node.attribute:
                if a.name == "kernel_shape":
                    attrs["kernel"] = list(a.ints)
                elif a.name == "strides":
                    attrs["strides"] = list(a.ints)
                elif a.name == "pads":
                    attrs["pads"] = list(a.ints)
                elif a.name == "auto_pad":
                    attrs["auto_pad"] = a.s.decode()
                elif a.name == "ceil_mode":
                    attrs["ceil_mode"] = int(a.i)
                elif a.name == "count_include_pad":
                    if int(a.i) != 0:
                        raise ValueError("count_include_pad=1 is not supported")
            if attrs.get("auto_pad") in (None, "NOTSET", ""):
                attrs.pop("auto_pad", None)
                attrs.setdefault("pads", [0, 0, 0, 0])
            else:
                attrs.pop("pads", None)
            attrs.setdefault("strides", [1, 1])
            attrs.setdefault("ceil_mode", 0)
            self.emit("max_pool" if op == "MaxPool" else "avg_pool",
                      [self.float_operand(ins[0])], outs[:1], **attrs)
            return
        if op == "Resize":
            self.convert_resize(node)
            return
        if op == "Concat":
            axis = 0
            for a in node.attribute:
                if a.name == "axis":
                    axis = a.i
            self.emit("concat", ins, outs[:1], axis=axis)
            return
        if op == "Reshape":
            shape_name = self.int_operand(ins[1])
            self.emit("reshape", [self.float_operand(ins[0]), shape_name], outs[:1])
            return
        if op == "Transpose":
            perm = None
            for a in node.attribute:
                if a.name == "perm":
                    perm = list(a.ints)
            self.emit("transpose", [self.float_operand(ins[0])], outs[:1], perm=perm)
            return
        if op in ("Squeeze", "Unsqueeze"):
            axes_name = None
            if len(ins) > 1 and self.given(ins[1]):
                axes_name = self.int_operand(ins[1])
            else:
                for a in node.attribute:
                    if a.name == "axes":
                        axes_name = self.int_const(np.asarray(list(a.ints), dtype=np.int64))
            self.emit(op.lower(), [self.float_operand(ins[0])] + ([axes_name] if axes_name else []),
                      outs[:1])
            return
        if op == "Slice":
            self.convert_slice(node)
            return
        if op == "Shape":
            self.emit("shape", [ins[0]], outs[:1])
            return
        if op == "Cast":
            to = None
            for a in node.attribute:
                if a.name == "to":
                    to = a.i
            kind = {1: "float", 6: "int", 7: "int", 9: "bool", 10: "float", 11: "float",
                    12: "int", 13: "int"}.get(to)
            if kind is None:
                raise ValueError("unsupported Cast target %s" % to)
            src = ins[0]
            arr = self.const_value(src)
            if arr is not None:
                if kind == "float" and _np_kind(arr) == "int":
                    self.weights[self.resolve(src) + ".f"] = np.asarray(arr, dtype=np.float32)
                    self.alias[outs[0]] = self.resolve(src) + ".f"
                    return
                if kind == "int" and _np_kind(arr) == "float":
                    self.iconsts[self.resolve(src) + ".i"] = _nested_list(
                        np.asarray(arr, dtype=np.int64))
                    self.alias[outs[0]] = self.resolve(src) + ".i"
                    return
            self.emit("cast", [src], outs[:1], to=kind)
            return
        if op == "Range":
            self.emit("range", [self.int_operand(x) for x in ins], outs[:1])
            return
        if op == "Expand":
            self.emit("expand", [self.resolve(ins[0]), self.int_operand(ins[1])], outs[:1])
            return
        if op == "Tile":
            self.emit("tile", [ins[0], self.int_operand(ins[1])], outs[:1])
            return
        if op == "Where":
            self.emit("where", [ins[0], self.float_operand(ins[1]),
                                self.float_operand(ins[2])], outs[:1])
            return
        if op == "TopK":
            axis = -1
            largest = 1
            sorted_ = 1
            for a in node.attribute:
                if a.name == "axis":
                    axis = a.i
                elif a.name == "largest":
                    largest = a.i
                elif a.name == "sorted":
                    sorted_ = a.i
            self.emit("topk", [self.float_operand(ins[0]), self.int_operand(ins[1])],
                      outs[:2], axis=axis, largest=largest, sorted=sorted_)
            return
        if op == "GatherND":
            batch_dims = 0
            for a in node.attribute:
                if a.name == "batch_dims":
                    batch_dims = a.i
            self.emit("gather_nd", [ins[0], ins[1]], outs[:1], batch_dims=batch_dims)
            return
        if op == "GridSample":
            attrs = {"align_corners": 0, "mode": "bilinear", "padding_mode": "zeros"}
            for a in node.attribute:
                if a.name == "align_corners":
                    attrs["align_corners"] = int(a.i)
                elif a.name == "mode":
                    attrs["mode"] = a.s.decode()
                elif a.name == "padding_mode":
                    attrs["padding_mode"] = a.s.decode()
            self.emit("grid_sample", [self.float_operand(ins[0]), self.float_operand(ins[1])],
                      outs[:1], **attrs)
            return
        if op == "Pad":
            self.convert_pad(node)
            return
        if op == "Split":
            axis = 0
            split_name = None
            num_outputs = None
            for a in node.attribute:
                if a.name == "axis":
                    axis = a.i
                elif a.name == "split":
                    split_name = self.int_const(np.asarray(list(a.ints), dtype=np.int64))
                elif a.name == "num_outputs":
                    num_outputs = int(a.i)
            if len(ins) > 1 and self.given(ins[1]):
                split_name = self.int_operand(ins[1])
            self.emit("split", [ins[0]] + ([split_name] if split_name else []), outs,
                      axis=axis, num_outputs=num_outputs)
            return
        if op == "Gather":
            axis = 0
            for a in node.attribute:
                if a.name == "axis":
                    axis = a.i
            self.emit("gather", [ins[0], self.int_operand(ins[1])], outs[:1], axis=axis)
            return
        if op == "Mod":
            fmod = 0
            for a in node.attribute:
                if a.name == "fmod":
                    fmod = a.i
            self.emit("mod", [ins[0], ins[1]], outs[:1], fmod=int(fmod))
            return
        if op == "Loop":
            self.convert_loop(node, outs)
            return
        raise NotImplementedError("unsupported ONNX op: %s" % op)

    def convert_node_unused_placeholder(self):
        pass

    def binary(self, ir_op: str, ins, outs, node):
        a, b = ins
        ka = self.const_value(a)
        kb = self.const_value(b)
        if ka is not None and kb is not None:
            # 两个都是常量：直接折叠成新常量
            va = np.asarray(ka, dtype=np.float32 if _np_kind(ka) == "float" or _np_kind(kb) == "float" else np.int64)
            vb = np.asarray(kb, dtype=va.dtype)
            fn = {"add": np.add, "sub": np.subtract, "mul": np.multiply, "div": np.divide}[ir_op]
            result = fn(va, vb)
            if va.dtype == np.int64:
                self.iconsts[self.resolve(outs[0])] = _nested_list(result.astype(np.int64))
            else:
                self.weights[self.resolve(outs[0])] = result.astype(np.float32)
            return
        # 若一侧是整型常量、另一侧不是常量，则按整型运算传递
        def operand(name):
            arr = self.const_value(name)
            if arr is not None:
                return self.int_operand(name) if _np_kind(arr) != "float" else self.float_operand(name)
            return self.resolve(name)
        self.emit(ir_op, [operand(a), operand(b)], outs[:1])

    def convert_constant(self, node):
        out = node.output[0]
        value = None
        for a in node.attribute:
            if a.name == "value":
                value = numpy_helper.to_array(a.t)
            elif a.name == "value_float":
                value = np.asarray(a.f, dtype=np.float32)
            elif a.name == "value_floats":
                value = np.asarray(list(a.floats), dtype=np.float32)
            elif a.name == "value_int":
                value = np.asarray(a.i, dtype=np.int64)
            elif a.name == "value_ints":
                value = np.asarray(list(a.ints), dtype=np.int64)
        if value is None:
            raise ValueError("Constant node without a supported value: %s" % out)
        if value.size == 0:
            self.iconsts[out] = []
        elif _np_kind(value) == "float":
            self.weights[out] = np.asarray(value, dtype=np.float32)
        else:
            self.iconsts[out] = _nested_list(np.asarray(value, dtype=np.int64))

    def convert_bn(self, node):
        x = self.float_operand(node.input[0])
        scale = np.asarray(self.const_value(node.input[1]), dtype=np.float32)
        bias = np.asarray(self.const_value(node.input[2]), dtype=np.float32)
        mean = np.asarray(self.const_value(node.input[3]), dtype=np.float32)
        var = np.asarray(self.const_value(node.input[4]), dtype=np.float32)
        eps = 1e-5
        for a in node.attribute:
            if a.name == "epsilon":
                eps = a.f
        inv = 1.0 / np.sqrt(var + eps)
        # 通道维的长度要按实际输入的秩对齐，所以这里只存一维系数，
        # 对齐的事交给解释器的 bn 算子做
        s = np.ascontiguousarray(scale * inv, dtype=np.float32).reshape(-1)
        b = np.ascontiguousarray(bias - mean * scale * inv, dtype=np.float32).reshape(-1)
        self.bn_count += 1
        sname = self.add_weight("bn.%d.scale" % self.bn_count, s)
        bname = self.add_weight("bn.%d.shift" % self.bn_count, b)
        self.emit("bn", [x, sname, bname], [node.output[0]])

    def convert_resize(self, node):
        ins = list(node.input)
        x = ins[0]
        attrs = {"mode": "nearest", "coord": "asymmetric", "nearest_mode": "floor"}
        for a in node.attribute:
            if a.name == "mode":
                attrs["mode"] = a.s.decode()
            elif a.name == "coordinate_transformation_mode":
                attrs["coord"] = a.s.decode()
            elif a.name == "nearest_mode":
                attrs["nearest_mode"] = a.s.decode()
        scales_name = None
        sizes_name = None
        if len(ins) >= 3 and self.given(ins[2]):
            sc = self.const_value(ins[2])
            if sc is not None:
                if sc.size > 0:
                    attrs["scales"] = [float(v) for v in sc.reshape(-1).tolist()]
            else:
                raise ValueError("resize with runtime scales is not supported")
        if len(ins) >= 4 and self.given(ins[3]):
            sz = self.const_value(ins[3])
            if sz is not None:
                if sz.size > 0:
                    attrs["sizes"] = [int(v) for v in sz.reshape(-1).tolist()]
            else:
                # 尺寸在运行时算出来的（常见：取输入的 N、C 再加上目标 H、W）
                sizes_name = self.int_operand(ins[3])
        args = [x]
        if sizes_name:
            args.append(sizes_name)
        mode = attrs["mode"]
        if mode == "linear":
            attrs["mode"] = "bilinear"
        self.emit("resize", args, node.output[:1], **attrs)

    def convert_slice(self, node):
        ins = list(node.input)
        data = ins[0]
        def from_attr(name):
            for a in node.attribute:
                if a.name == name:
                    return list(a.ints)
            return None
        starts = self.int_operand(ins[1]) if len(ins) > 1 and ins[1] else \
            self.int_const(np.asarray(from_attr("starts"), dtype=np.int64))
        ends = self.int_operand(ins[2]) if len(ins) > 2 and ins[2] else \
            self.int_const(np.asarray(from_attr("ends"), dtype=np.int64))
        axes = None
        if len(ins) > 3 and self.given(ins[3]):
            axes = self.int_operand(ins[3])
        elif from_attr("axes") is not None:
            axes = self.int_const(np.asarray(from_attr("axes"), dtype=np.int64))
        steps = None
        if len(ins) > 4 and self.given(ins[4]):
            steps = self.int_operand(ins[4])
        args = [data, starts, ends]
        if axes is not None:
            args.append(axes)
            if steps is not None:
                args.append(steps)
        self.emit("slice", args, node.output[:1])

    def convert_pad(self, node):
        ins = list(node.input)
        mode = "constant"
        const_value = 0.0
        for a in node.attribute:
            if a.name == "mode":
                mode = a.s.decode()
            elif a.name == "value":
                const_value = a.f
        pads_arr = self.const_value(ins[1]) if len(ins) > 1 and self.given(ins[1]) else None
        pads = None
        pads_name = None
        if pads_arr is not None and pads_arr.ndim == 1:
            pads = [int(v) for v in pads_arr.tolist()]
        elif ins[1]:
            pads_name = self.int_operand(ins[1])
        if len(ins) > 2 and self.given(ins[2]):
            cv = self.const_value(ins[2])
            if cv is not None and cv.size == 1:
                const_value = float(cv.reshape(-1)[0])
        if pads is not None:
            self.emit("pad", [ins[0]], node.output[:1], mode=mode, pads=pads, value=const_value)
        else:
            self.emit("pad", [ins[0], pads_name], node.output[:1], mode=mode, value=const_value)

    # ---- 表格模型的解码循环 ----
    def convert_loop(self, node, outs):
        """SLANet 表格模型的 Loop 换成自定义算子 slanet_decoder

        循环体是固定的解码步骤（注意力读入 + GRU + 两个输出头 + 写数组），
        C++ 侧按同一套步骤实现。这里只登记权重并把几个标量记成属性。
        """
        if self.kind != "table":
            raise ValueError("only the table decoder loop is supported")
        body = None
        for a in node.attribute:
            if a.name == "body":
                body = a.g
        if body is None:
            raise ValueError("loop node has no body")
        if len(outs) < 9:
            raise ValueError("loop node has %d outputs, expected 9" % len(outs))
        inits = {t.name: numpy_helper.to_array(t) for t in body.initializer}
        defined = set(inits) | {i.name for i in body.input} | {o for n in body.node for o in n.output}
        outer = []
        for n in body.node:
            for x in n.input:
                if x and x not in defined and x not in outer:
                    outer.append(x)
        if len(outer) != 1:
            raise ValueError("loop body uses %d outer values, expected 1: %s" % (len(outer), outer))
        spec = {
            "att_key":     ("linear_0.w_0", (96, 256)),
            "att_query":   ("linear_1.w_0", (256, 256)),
            "att_query_b": ("linear_1.b_0", (256,)),
            "att_score":   ("linear_2.w_0", (256, 1)),
            "gru_x_w":     ("Transpose.3", (146, 768)),
            "gru_x_b":     ("gru_cell_0.b_0", (768,)),
            "gru_h_w":     ("Transpose.5", (256, 768)),
            "gru_h_b":     ("gru_cell_0.b_1", (768,)),
            "fc_stru_w":   ("linear_3.w_0", (256, 256)),
            "fc_stru_b":   ("linear_3.b_0", (256,)),
            "fc_cls_w":    ("linear_4.w_0", (256, 50)),
            "fc_cls_b":    ("linear_4.b_0", (50,)),
            "fc_loc1_w":   ("linear_5.w_0", (256, 256)),
            "fc_loc1_b":   ("linear_5.b_0", (256,)),
            "fc_loc2_w":   ("linear_6.w_0", (256, 8)),
            "fc_loc2_b":   ("linear_6.b_0", (8,)),
        }
        weights = {}
        for role, (name, shape) in spec.items():
            if name not in inits:
                raise ValueError("loop body has no initializer %s" % name)
            arr = np.asarray(inits[name], dtype=np.float32)
            if tuple(arr.shape) != shape:
                raise ValueError("loop weight %s has shape %s, expected %s" % (name, arr.shape, shape))
            weights[role] = self.add_weight("slanet." + name, arr)

        def body_scalar(name):
            arr = np.asarray(inits[name]).reshape(-1)
            if arr.size != 1:
                raise ValueError("loop constant %s is not a scalar" % name)
            return int(arr[0])

        self.emit("slanet_decoder", [outer[0]], outs,
                  depth=body_scalar("p2o.sub_block.pd_op.full.0.0"),
                  eos=body_scalar("p2o.sub_block.pd_op.full.8.0"),
                  max_steps=body_scalar("Gather.1"), hidden=256, weights=weights)

    # ---- 主流程 ----
    def run(self, graph_outputs):
        self.prepare()
        nodes = self.graph.node
        # 先扫一遍找出 GELU 链：链上的其他节点在后面主循环里跳过
        gelu_roots = {}
        for idx, node in enumerate(nodes):
            if node.op_type == "Mul":
                gelu_input = self.find_gelu(idx)
                if gelu_input is not None:
                    gelu_roots[idx] = gelu_input
        for idx, node in enumerate(nodes):
            if idx in self.consumed:
                continue
            if idx in gelu_roots:
                self.emit("gelu", [gelu_roots[idx]], node.output[:1])
                continue
            try:
                self.convert_node(idx, node)
            except Exception as exc:
                raise RuntimeError("node %d %s failed: %s" % (idx, node.op_type, exc))

        inputs = []
        initializer_names = set(t.name for t in self.graph.initializer)
        for value in self.graph.input:
            if value.name in initializer_names:
                continue
            dims = []
            for d in value.type.tensor_type.shape.dim:
                if d.dim_param:
                    dims.append(d.dim_param)
                else:
                    dims.append(int(d.dim_value))
            dtype = value.type.tensor_type.elem_type
            kind = "float" if dtype in (1, 10, 11) else "int"
            inputs.append({"name": self.resolve(value.name), "shape": dims, "dtype": kind})

        outputs = []
        for value in graph_outputs:
            outputs.append(self.resolve(value))

        program = {
            "version": 1,
            "kind": self.kind,
            "inputs": inputs,
            "outputs": outputs,
            "iconsts": self.iconsts,
            # 权重的逻辑（ONNX）形状：ggml 张量只存 ne，恢复不出一维系数、标量等低秩形状
            "weights": {name: list(arr.shape) for name, arr in self.weights.items()},
            "ops": self.ops,
        }
        # 所有引用的名字必须在权重或值里出现，这里只是导出时顺手记一下数量
        return program


def convert(args):
    model = onnx.load(args.model)
    graph = model.graph
    conv = Converter(graph, args.kind)
    program = conv.run([o.name for o in graph.output])
    metas = {
        "agentxx.paddle_ocr.arch": args.kind,
        "agentxx.paddle_ocr.version": 1,
        "agentxx.paddle_ocr.program": json.dumps(program, ensure_ascii=False,
                                                separators=(",", ":")),
    }
    weights = conv.weights

    if args.kind == "rec":
        if args.chars:
            with open(args.chars, "r", encoding="utf-8") as f:
                chars = [line.rstrip("\r\n") for line in f.read().split("\n")]
            # 文件末尾的换行会多出一个空串
            if chars and chars[-1] == "":
                chars.pop()
            metas["agentxx.paddle_ocr.chars"] = chars
        elif args.yaml:
            chars, _ = read_yaml_chars(args.yaml)
            metas["agentxx.paddle_ocr.chars"] = chars
        else:
            raise SystemExit("rec 模型需要 --chars 或 --yaml 提供字符表")
    elif args.kind == "layout":
        metas["agentxx.paddle_ocr.labels"] = LAYOUT_LABELS
    elif args.kind == "table":
        if not args.yaml:
            raise SystemExit("table 模型需要 --yaml 提供字典")
        chars, merge_no_span = read_yaml_chars(args.yaml)
        metas["agentxx.paddle_ocr.table.dict"] = build_table_dict(chars, merge_no_span)

    write_gguf(args.out, metas, weights)
    ops = program["ops"]
    print("wrote %s: %d ops, %d tensors, program %.1f KB" % (
        args.out, len(ops), len(weights), len(metas["agentxx.paddle_ocr.program"]) / 1024.0))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kind", required=True, choices=["det", "rec", "cls", "doc_ori", "unwarp",
                                                      "layout", "table"])
    ap.add_argument("--model", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--chars")
    ap.add_argument("--yaml")
    args = ap.parse_args()
    convert(args)


if __name__ == "__main__":
    main()
