"""Train an 8x8 digit MLP, export integer TFLite and generate LiteRT test vectors."""
from pathlib import Path
import flatbuffers
import numpy as np
import tflite as tf
from ai_edge_litert.interpreter import Interpreter, OpResolverType
from sklearn.datasets import load_digits
from sklearn.neural_network import MLPClassifier

HERE = Path(__file__).parent
b = flatbuffers.Builder(4096)


def vector(start, values):
    start(b, len(values))
    for value in reversed(values):
        b.PrependUOffsetTRelative(value)
    return b.EndVector()


def buffer(array=None):
    if array is not None:
        data = b.CreateByteVector(array.tobytes())
    tf.BufferStart(b)
    if array is not None:
        tf.BufferAddData(b, data)
    return tf.BufferEnd(b)


def tensor(name, shape, buf, scale, bias=False):
    label = b.CreateString(name)
    dims = b.CreateNumpyVector(np.array(shape, '<i4'))
    scales = b.CreateNumpyVector(np.array([scale], '<f4'))
    zeros = b.CreateNumpyVector(np.array([0], '<i8'))
    tf.QuantizationParametersStart(b)
    tf.QuantizationParametersAddScale(b, scales)
    tf.QuantizationParametersAddZeroPoint(b, zeros)
    quant = tf.QuantizationParametersEnd(b)
    tf.TensorStart(b)
    tf.TensorAddName(b, label)
    tf.TensorAddShape(b, dims)
    tf.TensorAddType(b, tf.TensorType.INT32 if bias else tf.TensorType.INT8)
    tf.TensorAddBuffer(b, buf)
    tf.TensorAddQuantization(b, quant)
    return tf.TensorEnd(b)


def dense(start, relu):
    inputs = b.CreateNumpyVector(np.arange(start, start + 3, dtype='<i4'))
    outputs = b.CreateNumpyVector(np.array([start + 3], '<i4'))
    tf.FullyConnectedOptionsStart(b)
    if relu:
        tf.FullyConnectedOptionsAddFusedActivationFunction(b, tf.ActivationFunctionType.RELU)
    opts = tf.FullyConnectedOptionsEnd(b)
    tf.OperatorStart(b)
    tf.OperatorAddInputs(b, inputs)
    tf.OperatorAddOutputs(b, outputs)
    tf.OperatorAddBuiltinOptionsType(b, tf.BuiltinOptions.FullyConnectedOptions)
    tf.OperatorAddBuiltinOptions(b, opts)
    return tf.OperatorEnd(b)


def export(net):
    # Symmetric per-tensor quantization. Bias scales equal input * weight.
    arrays = []
    tensors = [tensor('pixels', [1, 64], 0, 1/112)]
    for i, (w, bias) in enumerate(zip(net.coefs_, net.intercepts_)):
        xscale, yscale = [(1/112, 1/16), (1/16, 1/8)][i]
        wscale = float(abs(w).max()) / 127
        arrays.append(np.rint(w.T / wscale).astype('i1'))
        arrays.append(np.rint(bias / (xscale * wscale)).astype('<i4'))
        tensors += [tensor(f'w{i}', w.T.shape, 2*i+1, wscale),
                    tensor(f'b{i}', bias.shape, 2*i+2, xscale*wscale, True),
                    tensor(f'y{i}', [1, len(bias)], 0, yscale)]
    tensors = vector(tf.SubGraphStartTensorsVector, tensors)
    ops = vector(tf.SubGraphStartOperatorsVector, [dense(0, True), dense(3, False)])
    inputs = b.CreateNumpyVector(np.array([0], '<i4'))
    outputs = b.CreateNumpyVector(np.array([6], '<i4'))
    tf.SubGraphStart(b)
    tf.SubGraphAddInputs(b, inputs)
    tf.SubGraphAddOutputs(b, outputs)
    tf.SubGraphAddTensors(b, tensors)
    tf.SubGraphAddOperators(b, ops)
    graphs = vector(tf.ModelStartSubgraphsVector, [tf.SubGraphEnd(b)])
    tf.OperatorCodeStart(b)
    tf.OperatorCodeAddVersion(b, 4)
    tf.OperatorCodeAddBuiltinCode(b, tf.BuiltinOperator.FULLY_CONNECTED)
    tf.OperatorCodeAddDeprecatedBuiltinCode(b, tf.BuiltinOperator.FULLY_CONNECTED)
    codes = vector(tf.ModelStartOperatorCodesVector, [tf.OperatorCodeEnd(b)])
    buffers = vector(tf.ModelStartBuffersVector, [buffer()] + [buffer(a) for a in arrays])
    tf.ModelStart(b)
    tf.ModelAddVersion(b, 3)
    tf.ModelAddSubgraphs(b, graphs)
    tf.ModelAddOperatorCodes(b, codes)
    tf.ModelAddBuffers(b, buffers)
    b.Finish(tf.ModelEnd(b), file_identifier=b'TFL3')
    return bytes(b.Output())


def main():
    x, y = load_digits(return_X_y=True)
    # Reserve the first 32 images before training. Each pixel is 0..16.
    net = MLPClassifier((32,), random_state=42, max_iter=500)
    net.fit(x[32:]/16, y[32:])
    model = export(net)
    runtime = Interpreter(model_content=model,
                          experimental_op_resolver_type=OpResolverType.BUILTIN_REF)
    runtime.allocate_tensors()
    cases, correct = bytearray(), 0
    for pixels, digit in zip(x[:32], y[:32]):
        image = (pixels * 7).astype('i1')
        runtime.set_tensor(0, image[None])
        runtime.invoke()
        scores = runtime.get_tensor(6)[0]
        correct += int(scores.argmax() == digit)
        cases.extend(image.tobytes() + scores.tobytes() + bytes([digit]))
    print(f'LiteRT reference: {correct}/32 correct, {len(model)} model bytes')
    (HERE / 'digits.tflite').write_bytes(model)
    (HERE / 'digits.cases').write_bytes(cases)


if __name__ == '__main__':
    main()
