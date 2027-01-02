#include "CKJitWGSL.h"
#include "XString.h"

#include <cstring>

// Keep individual expressions in XString and stream the complete program
// into a growable byte array without truncating large fixed-function shaders.
class WGSLWriter {
public:
    explicit WGSLWriter(XArray<char> &source) : m_Source(source) { m_Source.Resize(0); }

    void operator+=(const char *text) { Append(text, int(std::strlen(text))); }

    void operator+=(const XString &text) { Append(text.CStr(), text.Length()); }

private:
    void Append(const char *text, int count)
    {
        if (!count)
            return;
        int offset = m_Source.Size();
        if (offset + count > m_Source.Allocated())
            m_Source.Reserve(2 * (offset + count));
        m_Source.Resize(offset + count);
        std::memcpy(m_Source.Begin() + offset, text, count);
    }

    XArray<char> &m_Source;
};

static XString operator+(const char *prefix, const XString &suffix)
{
    XString text(prefix);
    text += suffix;
    return text;
}

static XString Number(unsigned value)
{
    XString result;
    result << value;
    return result;
}

static XString FloatLiteral(float value)
{
    XString result;
    result.Format("%.6f", double(value));
    return result;
}

static XString Type(CKJitType type, bool u = false)
{
    XString scalar = u ? "u32" : CKJitIsBool(type) ? "bool" : CKJitIsInt(type) ? "i32" : "f32";
    unsigned width = CKJitComponentCount(type);
    return width == 1 ? scalar : "vec" + Number(width) + "<" + scalar + ">";
}

static XString V(unsigned i)
{
    return "n" + Number(i);
}

static XString Expr(const CKJitShader &shader, const CKJitNode &n, const uint32_t *rows)
{
    const auto *op = n.Operands, *imm = n.Imm;
    XString a = V(op[0]), b = V(op[1]), c = V(op[2]), t = Type(n.Type);
    unsigned w = CKJitComponentCount(n.Type);
    XString slot = Number(imm[0]), tex = "tex" + slot, args = tex + ",smp" + slot + "," + a;
    switch (n.Op) {
    case CKJIT_OP_CONSTANT: {
        XString result = t + "(";
        for (unsigned j = 0; j < w; ++j) {
            if (j)
                result += ",";
            if (CKJitIsBool(n.Type))
                result += imm[j] ? "true" : "false";
            else
                result += "bitcast<" + Type(CKJitScalarOf(n.Type)) + ">(" + Number(imm[j]) + "u)";
        }
        return result + ")";
    }
    case CKJIT_OP_INPUT:
        return "in" + slot;
    case CKJIT_OP_UNIFORM:
        return "data[" + Number(rows[imm[1]] + imm[0]) + "]";
    case CKJIT_OP_SWIZZLE: {
        if (CKJitComponentCount(shader.Nodes[op[0]].Type) == 1)
            return t + "(" + a + ")";
        a += ".";
        for (unsigned i = 0; i < w; ++i)
            a += "xyzw"[imm[i]];
        return a;
    }
    case CKJIT_OP_CONSTRUCT: {
        XString x = t + "(" + a;
        for (int j = 1; j < n.OperandCount; ++j)
            x += "," + V(op[j]);
        return x + ")";
    }
    case CKJIT_OP_ADD:
    case CKJIT_OP_IADD:
        return a + "+" + b;
    case CKJIT_OP_SUB:
    case CKJIT_OP_ISUB:
        return a + "-" + b;
    case CKJIT_OP_MUL:
    case CKJIT_OP_IMUL:
        return a + "*" + b;
    case CKJIT_OP_MAD:
        return "fma(" + a + "," + b + "," + c + ")";
    case CKJIT_OP_MIX:
        return "mix(" + a + "," + b + "," + c + ")";
    case CKJIT_OP_DIV:
        return a + "/" + b;
    case CKJIT_OP_IMIN:
    case CKJIT_OP_MIN:
        return "min(" + a + "," + b + ")";
    case CKJIT_OP_IMAX:
    case CKJIT_OP_MAX:
        return "max(" + a + "," + b + ")";
    case CKJIT_OP_NEG:
        return "-" + a;
    case CKJIT_OP_ABS:
        return "abs(" + a + ")";
    case CKJIT_OP_SATURATE:
        return "saturate(" + a + ")";
    case CKJIT_OP_FLOOR:
        return "floor(" + a + ")";
    case CKJIT_OP_CEIL:
        return "ceil(" + a + ")";
    case CKJIT_OP_ROUND_EVEN:
        return "round(" + a + ")";
    case CKJIT_OP_EXP2:
        return "exp2(" + a + ")";
    case CKJIT_OP_LOG2:
        return "log2(" + a + ")";
    case CKJIT_OP_SQRT:
        return "sqrt(" + a + ")";
    case CKJIT_OP_RSQRT:
        return "inverseSqrt(" + a + ")";
    case CKJIT_OP_DOT:
        return "dot(" + a + "," + b + ")";
    case CKJIT_OP_DDX:
        return "dpdx(" + a + ")";
    case CKJIT_OP_DDY:
        return "dpdy(" + a + ")";
    case CKJIT_OP_ILT:
    case CKJIT_OP_LT:
        return a + "<" + b;
    case CKJIT_OP_ILE:
    case CKJIT_OP_LE:
        return a + "<=" + b;
    case CKJIT_OP_IEQ:
    case CKJIT_OP_EQ:
        return a + "==" + b;
    case CKJIT_OP_INE:
    case CKJIT_OP_NE:
        return a + "!=" + b;
    case CKJIT_OP_FTOI:
    case CKJIT_OP_ITOF:
        return t + "(" + a + ")";
    case CKJIT_OP_IMOD:
        return "((" + a + "%" + b + ")+" + b + ")%" + b;
    case CKJIT_OP_ISHR:
        return a + ">>(" + Type(n.Type, true) + "(" + b + ") & " + Type(n.Type, true) + "(31u))";
    case CKJIT_OP_IAND:
    case CKJIT_OP_AND:
        return a + "&" + b;
    case CKJIT_OP_OR:
        return a + "|" + b;
    case CKJIT_OP_NOT:
        return "!" + a;
    case CKJIT_OP_ANY:
        return "any(" + a + ")";
    case CKJIT_OP_ALL:
        return "all(" + a + ")";
    case CKJIT_OP_SELECT:
        return "select(" + c + "," + b + "," + a + ")";
    case CKJIT_OP_SAMPLE:
        return "textureSampleBias(" + args + ",clamp(" + b + ",-16.0,15.99))";
    case CKJIT_OP_SAMPLE_LEVEL:
        return "textureSampleLevel(" + args + "," + b + ")";
    case CKJIT_OP_SAMPLE_GRAD:
        return "textureSampleGrad(" + args + "," + b + "," + c + ")";
    case CKJIT_OP_SAMPLE_CMP:
        return "textureSampleCompare(" + args + "," + b + ")";
    case CKJIT_OP_SAMPLE_CMP_LEVEL_ZERO:
        return "textureSampleCompareLevel(" + args + "," + b + ")";
    case CKJIT_OP_LEVELS:
        return "i32(textureNumLevels(" + tex + "))";
    case CKJIT_OP_SIZE:
        return t + "(textureDimensions(" + tex + "," + a + "))";
    case CKJIT_OP_LOAD: {
        XString val = "textureLoad(" + tex + "," + a + (imm[1] == CKJIT_SAMPLER_3D ? ".xyz," : ".xy,") + a +
                      (imm[1] == CKJIT_SAMPLER_3D ? ".w)" : ".z)");
        return imm[1] == CKJIT_SAMPLER_2D_COMPARE ? "vec4f(" + val + ")" : val;
    }
    case CKJIT_OP_CALC_LOD: {
        XString size = "textureDimensions(" + tex + ",0)";
        if (imm[1] == CKJIT_SAMPLER_CUBE)
            return "cubeLod(" + a + ",f32(" + size + ".x))";
        XString coords = a + "*" + (imm[1] == CKJIT_SAMPLER_3D ? "vec3f(" : "vec2f(") + size + ")";
        return "log2(max(length(dpdx(" + coords + ")),length(dpdy(" + coords + "))))";
    }
    default:
        return {};
    }
}

// Region results need storage in the enclosing scope. Commit loop carries in
// parallel so that a subsequent result can still reference the previous value.
static bool Body(const CKJitShader &s, const uint32_t *rows, WGSLWriter &out)
{
    const auto &nodes = s.Nodes;
    XArray<int> ends;
    ends.Resize(nodes.Size());
    ends.Memset(0);
    for (int i = 0; i < nodes.Size(); ++i) {
        const auto &n = nodes[i];
        if (n.Op == CKJIT_OP_ENDIF)
            ends[nodes[n.Operands[0]].Operands[0]] = i;
        if (n.Op == CKJIT_OP_ENDLOOP)
            ends[n.Operands[0]] = i;
    }
    for (int i = 0; i < nodes.Size(); ++i) {
        const auto &n = nodes[i];
        auto a = n.Operands[0];
        if (n.Op == CKJIT_OP_IF || n.Op == CKJIT_OP_LOOP) {
            for (int j = ends[i] + 1; j < nodes.Size(); ++j) {
                const auto &r = nodes[j];
                if (r.Op != CKJIT_OP_PHI && r.Op != CKJIT_OP_RESULT)
                    break;
                out += "var " + V(j) + ":" + Type(r.Type);
                if (r.Op == CKJIT_OP_RESULT)
                    out += "=" + V(nodes[r.Operands[0]].Operands[0]);
                out += ";\n";
            }
            XString k = "k" + Number(i);
            if (n.Op == CKJIT_OP_IF)
                out += "if (" + V(a) + "){\n";
            else
                out += "for(var " + k + "=0;" + k + "<min(" + V(a) + "," + Number(n.Imm[0]) + ");" + k +
                       "++){\n";
        } else if (n.Op == CKJIT_OP_ELSE || n.Op == CKJIT_OP_ENDIF) {
            for (int j = (n.Op == CKJIT_OP_ELSE ? ends[a] : i) + 1;
                 j < nodes.Size() && nodes[j].Op == CKJIT_OP_PHI; ++j)
                out += V(j) + "=" + V(nodes[j].Operands[n.Op == CKJIT_OP_ENDIF]) + ";\n";
            out += n.Op == CKJIT_OP_ELSE ? "}else{\n" : "}\n";
        } else if (n.Op == CKJIT_OP_CARRY) {
            int j = ends[n.Operands[1]] + 1;
            while (j < nodes.Size() && nodes[j].Operands[0] != unsigned(i))
                ++j;
            if (j == nodes.Size())
                return false;
            out += "let " + V(i) + "=" + V(j) + ";\n";
        } else if (n.Op == CKJIT_OP_INDEX)
            out += "let " + V(i) + "=k" + Number(a) + ";\n";
        else if (n.Op == CKJIT_OP_ENDLOOP) {
            for (int j = i + 1; j < nodes.Size() && nodes[j].Op == CKJIT_OP_RESULT; ++j)
                out += V(j) + "=" + V(nodes[j].Operands[1]) + ";\n";
            out += "}\n";
        } else if (n.Op != CKJIT_OP_PHI && n.Op != CKJIT_OP_RESULT) {
            XString expr = Expr(s, n, rows);
            if (expr.IsEmpty())
                return false;
            out += "let " + V(i) + ":" + Type(n.Type) + "=" + expr + ";\n";
        }
    }
    return true;
}

bool CKJitEmitWGSL(const CKJitVertexShader &vs, const CKJitFragmentShader &fs, CKJitWGSLLayout &l,
                   XArray<char> &source)
{
    if (!CKJitVerify(vs) || !CKJitVerify(fs))
        return false;
    l.totalRows = l.textures = l.samplers = 0;
    for (int i = 0; i < 2; ++i) {
        const CKJitShader &s = i ? static_cast<const CKJitShader &>(fs) : vs;
        for (unsigned b = 0; b < s.UniformBufferCount; ++b) {
            l.rows[i][b] = l.totalRows;
            l.totalRows += s.UniformVec4Counts[b];
        }
        for (auto &n : s.Nodes)
            if (CKJitOpFlags(n.Op) & CKJIT_OPFLAG_TEXTURE) {
                auto slot = n.Imm[0];
                if ((l.textures & (1u << slot)) && unsigned(l.dimensions[slot]) != n.Imm[1])
                    return false;
                l.textures |= 1u << slot;
                l.dimensions[slot] = n.Imm[1];
                if (n.Op != CKJIT_OP_LOAD && n.Op != CKJIT_OP_SIZE && n.Op != CKJIT_OP_LEVELS &&
                    n.Op != CKJIT_OP_CALC_LOD)
                    l.samplers |= 1u << slot;
            }
    }
    unsigned clips = vs.ClipDistances.Size();
    bool native = clips && l.nativeClip;
    WGSLWriter src(source);
    src += native ? "enable clip_distances;\n" : "";
    if (l.totalRows)
        src += "@group(0) @binding(0) var<uniform> data:array<vec4f," + Number(l.totalRows) + ">;\n";
    for (unsigned i = 0; i < 16; i++)
        if (l.textures & (1u << i)) {
            static const char *dims[] = {"2d<f32>", "cube<f32>", "3d<f32>", "depth_2d"};
            src += "@group(1) @binding(" + Number(i * 2) + ") var tex" + Number(i) + ":texture_" +
                   dims[l.dimensions[i]] + ";\n";
            if (l.samplers & (1u << i))
                src += "@group(1) @binding(" + Number(i * 2 + 1) + ") var smp" + Number(i) +
                       (l.dimensions[i] == 3 ? ":sampler_comparison;\n" : ":sampler;\n");
        }
    src += R"(fn cubeLod(d:vec3f, size:f32)->f32{
    let p=abs(d);
    let axis=select(select(2u,1u,p.y>p.z),0u,p.x>max(p.y,p.z));
    let major=d[axis];
    let dx=dpdx(d);
    let dy=dpdy(d);
    let gx=dx-d*(dx[axis]/major);
    let gy=dy-d*(dy[axis]/major);
    return log2(max(max(length(gx),length(gy))*0.5*size/abs(major),0.000001));
}
)";
    XString fields, assign, input, check, params, init;
    unsigned location = 0;
    auto field = [&]() { return "@location(" + Number(location++) + ") "; };
    for (auto &node : fs.Nodes)
        if (node.Op == CKJIT_OP_INPUT) {
            auto i = node.Imm[0];
            auto &attr = fs.Inputs[i];
            XString name = "in" + Number(i);
            if (attr.Kind == CKJIT_INPUT_FRAG_COORD) {
                input += "let " + name + "=f.pos;\n";
                continue;
            }
            const CKJitVertexOutput *match = nullptr;
            for (auto &o : vs.Outputs)
                if (o.Location == attr.Location && o.Kind == attr.Kind)
                    match = &o;
            if (!match || vs.Node(match->Value).Type != attr.Type())
                return false;
            fields += field() + (attr.Kind == CKJIT_INPUT_FLAT ? "@interpolate(flat) " : "") + name + ":" +
                      Type(attr.Type()) + ",\n";
            assign += "f." + name + "=" + V(match->Value.Id) + ";\n";
            input += "let " + name + "=f." + name + ";\n";
        }
    if (native) {
        assign += "f.distances=array<f32," + Number(clips) + ">(";
        for (auto v : vs.ClipDistances)
            assign += V(v.Id) + ",";
        assign += ");\n";
    } else
        for (unsigned i = 0; i < clips; i += 4) {
            XString name = "plane" + Number(i);
            fields += field() + name + ":vec4f,\n";
            assign += "f." + name + "=vec4f(";
            for (unsigned j = 0; j < 4; ++j)
                assign += (i + j < clips ? V(vs.ClipDistances[i + j].Id) : "0.0") + ",";
            assign += ");\n";
            check += "if(any(f." + name + "<vec4f(0.0))){discard;}\n";
        }
    if (l.clampDepth) {
        fields += field() + "@interpolate(linear) z:f32,\n";
        assign += "f.z=f.pos.z/f.pos.w; f.pos.z=0.5*f.pos.w;\n";
    }
    src += "struct VOut { @builtin(position) pos:vec4f,\n" + fields;
    if (native)
        src += "@builtin(clip_distances) distances:array<f32," + Number(clips) + ">,";
    src += "}\nstruct FIn { @builtin(position) pos:vec4f,\n" + fields + "}\n";
    for (auto &node : vs.Nodes)
        if (node.Op == CKJIT_OP_INPUT) {
            auto i = node.Imm[0];
            auto &a = vs.Inputs[i];
            unsigned index = a.Location;
            if (index >= 16)
                return false;
            unsigned size = l.attributes[index];
            XString name = "a" + Number(index);
            if (size)
                params += "@location(" + Number(index) + ") " + name + ":" +
                          Type(CKJitFloatType(size), a.Scalar == CKJIT_INPUT_UINT) + ",";
            init += "let in" + Number(i) + "=" + Type(a.Type()) + "(";
            for (unsigned j = 0; j < a.Components; ++j) {
                if (j < size)
                    init += (a.Scalar == CKJIT_INPUT_UINT ? "i32(" : "f32(") + name +
                            (size > 1 ? XString(".") + "xyzw"[j] : "") + "),";
                else
                    init += a.Scalar == CKJIT_INPUT_UINT
                                ? "0,"
                                : FloatLiteral(size ? float(j == 3) : l.defaults[index][j]) + ",";
            }
            init += ");\n";
        }
    src += "@vertex fn vs(" + params + ")->VOut{\n" + init;
    if (!Body(vs, l.rows[0], src))
        return false;
    src += "var f:VOut; f.pos=" + V(vs.Position.Id) + ";\n" + assign + "return f;}\n";
    src += "struct FOut { @location(0) color:vec4f,";
    if (l.clampDepth)
        src += "@builtin(frag_depth) z:f32,";
    src += "}\n@fragment fn fs(f:FIn)->FOut{\n" + input;
    if (!Body(fs, l.rows[1], src))
        return false;
    if (fs.Discard.IsValid())
        check += "if(" + V(fs.Discard.Id) + "){discard;}\n";
    src += check + "return FOut(" + V(fs.Color.Id) + (l.clampDepth ? ",saturate(f.z)" : "") + ");}\n";
    source.PushBack('\0');
    return true;
}
