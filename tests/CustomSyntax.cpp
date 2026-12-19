#include <Feather/Compiler.h>
#include <Feather/Runtime.h>

#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

using namespace Feather;

namespace
{

void Check(bool Good, const char* Message)
{
    if (!Good)
        throw std::runtime_error(Message);
}

std::string ReadTextFile(const std::string& Path)
{
    std::ifstream In(Path, std::ios::binary);
    if (!In)
        throw std::runtime_error("cannot open fixture: " + Path);
    std::ostringstream Buf;
    Buf << In.rdbuf();
    return Buf.str();
}

Value CallFn(const CompiledProgram& Program, Vm& Machine, const std::string& Name,
             const std::vector<Value>& Args = {})
{
    auto It = Program.Functions.find(Name);
    if (It == Program.Functions.end())
        throw std::runtime_error("missing function: " + Name);
    return Machine.Run(It->second, Args);
}

void TestVbLike(const std::string& Grammar)
{
    const char* Source = R"(
' VB-like Feather program testing Sub/Exit Sub, Function, ByRef, Generics (Of T), Class, Select Case, Try/Catch
Sub FunctionA(Param1 as Number)
    Exit Sub
End Sub

Sub Swap(ByRef a as Number, ByRef b as Number)
    Dim tmp as Number = a
    a = b
    b = tmp
End Sub

Class Box(Of T)
    Public Dim Value as T
    Public Sub New(v as T)
        Me.Value = v
    End Sub
    Public Function GetValue() as T
        Return Me.Value
    End Function
    Public Shared Function Create(x as T) as Box(Of T)
        Return Box(Of T)(x)
    End Function
End Class

Function Classify(n as Number) as String
    Select Case n
        Case 0
            Return "zero"
        Case 1, 2
            Return "small"
        Case Else
            Return "many"
    End Select
End Function

Function RunAll() as Number
    FunctionA(42)
    Dim x as Number = 10
    Dim y as Number = 25
    Swap(ByRef x, ByRef y)
    If x <> 25 Or y <> 10 Then
        Return -1
    End If

    Dim b as Box(Of Number) = Box(Of Number).Create(7)
    Dim sum as Number = b.GetValue() + x

    If Classify(0) <> "zero" Or Classify(2) <> "small" Or Classify(9) <> "many" Then
        Return -2
    End If

    Dim caught as Number = 0
    Try
        Throw Error("boom")
    Catch e As Error
        If e.message = "boom" Then
            caught = 100
        End If
    Finally
        sum = sum + 1
    End Try

    Return sum + caught
End Function
)";

    auto Program = CompileWithSyntax(Source, Grammar);
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "VB-like Initialize");
    auto Res = CallFn(Program, Machine, "RunAll");
    Check(Res.GetType() == ValueType::Number && Res.AsNumber() == 133.0,
          "VB-like RunAll expected 7 + 25 + 1 + 100 = 133");
}

void TestPythonLike(const std::string& Grammar)
{
    const char* Source = R"(
# Python-like Feather program testing indentation blocks, var, for-range, class/self/__init__,
# generics Box[T], @staticmethod, lambda, match/case, try/except/finally, pass
class Box[T]:
    value: T

    def __init__(self, v: T):
        self.value = v

    def read(self) -> T:
        return self.value

    @staticmethod
    def create(x: T) -> Box[T]:
        var b: Box[T] = Box[T](x)
        return b

def classify(n: int) -> str:
    match n:
        case 0:
            return "zero"
        case 1 | 2:
            return "small"
        case _:
            return "many"

def run_all() -> int:
    var total: int = 0
    for i in range(1, 6):
        total = total + i
    if total != 15:
        return -1
    elif total == 0:
        pass

    var box: Box[int] = Box[int].create(20)
    var adder = lambda a: int, b: int: a + b
    total = total + adder(box.read(), 5)

    if classify(0) != "zero" or classify(1) != "small" or classify(9) != "many":
        return -2

    var bonus: int = 0
    try:
        raise Error("py-err")
    except Error as err:
        if err.message == "py-err":
            bonus = 10
    finally:
        total = total + 2

    return total + bonus
)";

    auto Program = CompileWithSyntax(Source, Grammar);
    Vm Machine(Program.Program);
    Check(!Program.Initialize(Machine).IsError(), "Python-like Initialize");
    auto Res = CallFn(Program, Machine, "run_all");
    Check(Res.GetType() == ValueType::Number && Res.AsNumber() == 52.0,
          "Python-like run_all expected 15 + 25 + 2 + 10 = 52");
}

void TestSourceDirectives()
{
    const char* Sample = R"(// <!syntax vb.fgrammar>
// <!aabb xxx>
// <!xxxx bbbb>  trailing text makes this line invalid and stops scanning

// <! ccc xxx>
)";
    auto Dirs = ParseSourceDirectives(Sample);
    Check(Dirs.size() == 2, "expected exactly 2 valid leading directives");
    Check(Dirs[0].Key == "syntax" && Dirs[0].Value == "vb.fgrammar", "directive 0 mismatch");
    Check(Dirs[1].Key == "aabb" && Dirs[1].Value == "xxx", "directive 1 mismatch");

    // 空行开头直接停止
    auto EmptyFirst = ParseSourceDirectives("\n// <!syntax vb.fgrammar>\n");
    Check(EmptyFirst.empty(), "leading blank line must stop directive scan");

    // '!' 与属性名之间有空格不合法
    auto SpacedBang = ParseSourceDirectives("// <! syntax vb.fgrammar>\n");
    Check(SpacedBang.empty(), "space after <! must be rejected");
}

void TestNativeUnaffected()
{
    // 原生 Feather 语法（以及空 GrammarConfig 回退）必须 100% 不受干扰
    const char* Native = R"(
def FunctionA(Param1: number): number {
    return Param1 * 2;
}
)";
    auto P1 = Compile(Native);
    auto P2 = CompileWithSyntax(Native, "");
    Vm Machine1(P1.Program), Machine2(P2.Program);
    Check(!P1.Initialize(Machine1).IsError(), "native Initialize");
    Check(!P2.Initialize(Machine2).IsError(), "fallback Initialize");
    auto R1 = CallFn(P1, Machine1, "FunctionA", {Value::Number(21)});
    auto R2 = CallFn(P2, Machine2, "FunctionA", {Value::Number(21)});
    Check(R1.GetType() == ValueType::Number && R1.AsNumber() == 42.0, "native Compile result");
    Check(R2.GetType() == ValueType::Number && R2.AsNumber() == 42.0, "empty grammar fallback result");
}

} // namespace

int RunCustomSyntaxTests(int argc, char** argv)
{
    try
    {
        if (argc < 3)
            throw std::runtime_error("CustomSyntax test requires vb.fgrammar and python.fgrammar paths");
        const auto VbGrammar = ReadTextFile(argv[1]);
        const auto PyGrammar = ReadTextFile(argv[2]);
        TestSourceDirectives();
        TestNativeUnaffected();
        TestVbLike(VbGrammar);
        TestPythonLike(PyGrammar);
        std::cout << "CustomSyntax tests passed\n";
        return 0;
    }
    catch (const std::exception& Failure)
    {
        std::cerr << "CustomSyntax tests failed: " << Failure.what() << '\n';
        return 1;
    }
}
