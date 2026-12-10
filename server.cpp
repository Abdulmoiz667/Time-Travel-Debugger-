// ======================= TIME-TRAVEL DEBUGGER - SERVER TEMPLATE =======================

// Pipeline this file implements, top to bottom:
//   0. Receive  -- stream the client's .trace bytes straight to source.bin on disk
//   1. Pass 0X0   -- validity check (FUNC/FUNC_END matching)
//   2. Pass 0X1   -- resolve(): copy EVERY source line into resolve.bin as [offset][size][string], then patch CALL targets.
//   3. Pass 0X2   -- execute resolve.bin: tokenize ONE line at a time, update the call stack, take a snapshot -> Timeline
//   4. Pass 0X3   -- serialize Timeline -> session.tdbg(header + snapshot records + dense index)


#include <iostream>
#include <string>
#include <cstdint>
#include <fstream>
#include <unistd.h>
#include <algorithm>
#include <filesystem>
#include <sstream>
#include <vector>
#include <cstdio>
#include <charconv>
#include <limits>
#include <memory>
#include <stdexcept>
using namespace std;

// ---- Constants ----
const int32_t MAX_VARS_PER_FRAME = 16;
const int32_t MAX_STACK_DEPTH = 64;
const int32_t MAX_FUNCS = 128;
const int32_t MAX_TOKENS = MAX_VARS_PER_FRAME + 2; // kW + func_name + upto 16 params/args
const int32_t MAX_PATCHES = MAX_FUNCS * 4;
const uint64_t MAX_SOURCE_BYTES = 15ULL * 1024 * 1024; // sanity cap on the declared file length
// ---- Custom data structures

// Stack: back the live Call Stack during execution
template <typename T>
class Stack
{
    struct Node
    {
        T data;
        Node* next;
    };
    Node* top;
    int32_t count;

public:
    Stack() : top(nullptr), count(0) {}
    Stack(const Stack&) = delete;
    Stack& operator=(const Stack&) = delete;

    ~Stack()
    {
        while (top != nullptr)
        {
            Node* old = top;
            top = top->next;
            delete old;
        }
    }

    void push(const T& val)
    {
        if (count >= MAX_STACK_DEPTH)
            throw runtime_error("call stack is full");
        top = new Node{val, top};
        count++;
    }

    T pop()
    {
        T value = peek();
        Node* old = top;
        top = top->next;
        delete old;
        count--;
        return value;
    }

    T& peek()
    {
        if (isEmpty())
            throw runtime_error("call stack is empty");
        return top->data;
    }

    bool isEmpty() const { return top == nullptr; }
    int32_t depth() const { return count; }

    int32_t snapshot_into(T out[], int32_t maxLen) const
    {
        int32_t i = 0;
        for (Node* node = top; node != nullptr && i < maxLen; node = node->next)
            out[i++] = node->data;
        return i;
    }
};


// Timeline : doubly linked list of Snapshots
struct Snapshot; // fwd declaration;
struct TimelineNode
{
    Snapshot* data;
    TimelineNode* next;
    TimelineNode* prev;
};
class Timeline
{
    TimelineNode* head, * tail;
    int32_t stepCount;
    size_t bytes = 0;

public:
    Timeline() : head(nullptr), tail(nullptr), stepCount(0) {}
    Timeline(const Timeline&) = delete;
    Timeline& operator=(const Timeline&) = delete;
    ~Timeline();

    void record(unique_ptr<Snapshot> s);

    TimelineNode* begin() const { return head; }
    int32_t getStepCount() const { return stepCount; }
};

// Core structs
struct Variable
{
    string name;
    int32_t value;
};
struct Frame
{
    string func_name;
    int32_t argc;
    Variable argv[MAX_VARS_PER_FRAME];
    int32_t* argumentRefs[MAX_VARS_PER_FRAME];
    int32_t returnLine;
    Variable locals[MAX_VARS_PER_FRAME];
    int32_t localCount;
};
struct Snapshot
{
    int32_t lineNumber;
    string instruction;
    vector<Frame> callStack;
    int32_t stackDepth;
};
void Timeline::record(unique_ptr<Snapshot> s)
{
    size_t cost = sizeof(Snapshot) + sizeof(TimelineNode) + s->instruction.size();
    for (const Frame& frame : s->callStack)
    {
        cost += sizeof(Frame) + frame.func_name.size();
        for (int i = 0; i < frame.argc; i++) cost += frame.argv[i].name.size();
        for (int i = 0; i < frame.localCount; i++) cost += frame.locals[i].name.size();
    }
    if (cost > (128u << 20) - bytes)
        throw runtime_error("timeline exceeds 128 MiB");
    bytes += cost;
    TimelineNode* node = new TimelineNode{s.get(), nullptr, tail};
    s.release();
    if (tail == nullptr)
        head = node;
    else
        tail->next = node;
    tail = node;
    stepCount++;
}

Timeline::~Timeline()
{
    while (head != nullptr)
    {
        TimelineNode* old = head;
        head = head->next;
        delete old->data;
        delete old;
    }
}

struct TTDBHeader
{
    char magic[4]; // "TTDB"
    int32_t version;
    int32_t stepCount;
    int64_t indexOffset;
};
void writeNumber(ostream& out, uint64_t value, int width)
{
    for (int i = 0; i < width; i++)
    {
        out.put(static_cast<char>(value & 255));
        value >>= 8;
    }
}

void writeHeader(ostream& out, const TTDBHeader& h)
{
    out.write(h.magic, 4);
    writeNumber(out, h.version, 4);
    writeNumber(out, h.stepCount, 4);
    writeNumber(out, h.indexOffset, 8);
}

// resolve.bin - bookkeeping
struct FuncEntry
{
    string funcName;
    int64_t byteOffsetInResolveBin; // where this function's FUNC header record sits
};
struct PendingPatch
{
    int64_t byteOffsetOfOffsetField; // where in resolve.bin to seek back and overwrite
    string targetFuncName;
};



// PASS 0x0: READING source.bin + VALIDITY CHECK
bool validateProgram(const char* sourcePath)
{
    ifstream input(sourcePath);
    if (!input) return false;
    string line;
    bool inFunction = false;
    while (getline(input, line))
    {
        istringstream words(line.substr(0, line.find("//")));
        string op;
        if (!(words >> op)) continue;
        if (op == "func")
        {
            if (inFunction) return false;
            inFunction = true;
        }
        else
        {
            if (!inFunction) return false;
            if (op == "func_end") inFunction = false;
        }
    }
    return input.eof() && !input.bad() && !inFunction;
}

// PASS 0x1: RESOLVE() -> resolve.bin
int64_t writeResolveRecord(FILE* f, int64_t offsetField, const string& text)
{
    // writes one [offset(8B)][size(4B)][string] record at the current file position
    // returns this record's own starting byte position

    long position = ftell(f);
    uint32_t size = text.size();
    if (position < 0 || fwrite(&offsetField, 8, 1, f) != 1 ||
        fwrite(&size, 4, 1, f) != 1 || fwrite(text.data(), 1, size, f) != size)
        throw runtime_error("cannot write resolve record");
    return position;
}
int64_t readResolveRecord(FILE* f, string& outText)
{
    // reads one record at the current position and advances past it, returns the offset field - the raw line text comes back untouched in outText.
    int64_t offsetField;
    uint32_t size;

    if (fread(&offsetField, sizeof(offsetField), 1, f) != 1 ||
        fread(&size, sizeof(size), 1, f) != 1 || size > MAX_SOURCE_BYTES)
        throw runtime_error("invalid or missing resolve record");

    outText.resize(size);
    if (fread(outText.data(), 1, size, f) != size)
        throw runtime_error("incomplete resolve record");

    return offsetField;
}
int64_t resolveProgram(const char* sourcePath, const char* resolveBinPath,
                       vector<int64_t>& offsets)
{
    ifstream source(sourcePath);
    unique_ptr<FILE, int (*)(FILE*)> out(fopen(resolveBinPath, "wb"), fclose);
    if (!source || !out) throw runtime_error("cannot open source or resolve file");
    vector<FuncEntry> functions;
    vector<PendingPatch> patches;
    string line;
    int64_t mainOffset = -1;
    while (getline(source, line))
    {
        long pos = ftell(out.get());
        offsets.push_back(writeResolveRecord(out.get(), pos, line));
        istringstream words(line.substr(0, line.find("//")));
        string op, name;
        words >> op >> name;
        if (op == "func")
        {
            if (name.empty() || functions.size() >= MAX_FUNCS)
                throw runtime_error("invalid function declaration");
            for (const auto& entry : functions)
                if (entry.funcName == name) throw runtime_error("duplicate function: " + name);
            functions.push_back({name, pos});
            if (name == "main") mainOffset = pos;
        }
        else if (op == "call")
        {
            if (patches.size() >= MAX_PATCHES) throw runtime_error("too many calls");
            patches.push_back({pos, name});
        }
    }
    if (!source.eof() || source.bad()) throw runtime_error("source read failed");
    for (const auto& patch : patches)
    {
        auto target = find_if(functions.begin(), functions.end(), [&](const FuncEntry& entry) {
            return entry.funcName == patch.targetFuncName;
        });
        if (target == functions.end()) throw runtime_error("undefined function: " + patch.targetFuncName);
        if (fseek(out.get(), patch.byteOffsetOfOffsetField, SEEK_SET) != 0 ||
            fwrite(&target->byteOffsetInResolveBin, 8, 1, out.get()) != 1)
            throw runtime_error("cannot patch call");
    }
    if (fclose(out.release()) != 0) throw runtime_error("cannot finish resolve file");
    return mainOffset;
}

// PASS 0x2: EXECUTION (tokenization happens here)
enum TokenType
{
    KEYWORD,
    IDENTIFIER,
    PARAM
};
struct Token
{
    TokenType type;
    string text;
};
int32_t tokenizeLine(const string& line, Token tokens[], int32_t maxTokens)
{
    int32_t count = 0;
    size_t i = 0;
    const string spaces = " \t\r\n\v\f";

    while (i < line.length())
    {
        if (spaces.find(line[i]) != string::npos)
        {
            i++;
            continue;
        }

        if (count >= maxTokens)
        {
            return -1;
        }

        string word = "";
        while (i < line.length() && spaces.find(line[i]) == string::npos)
        {
            word += line[i];
            i++;
        }

        tokens[count].text = word;
        if (count == 0)
        {
            tokens[count].type = KEYWORD;
        }
        else if (count == 1)
        {
            tokens[count].type = IDENTIFIER;
        }
        else
        {
            tokens[count].type = PARAM;
        }
        count++;
    }
    return count;
}
unique_ptr<Snapshot> buildSnapshot(Stack<Frame>& callStack)
{
    auto snapshot = make_unique<Snapshot>();
    snapshot->callStack.resize(callStack.depth());
    snapshot->stackDepth = callStack.snapshot_into(snapshot->callStack.data(), callStack.depth());
    for (int i = 0; i < snapshot->stackDepth; i++)
    {
        Frame& frame = snapshot->callStack[i];
        for (int j = 0; j < frame.argc; j++)
        {
            frame.argv[j].value = *frame.argumentRefs[j];
            frame.argumentRefs[j] = nullptr;
        }
    }
    return snapshot;
}

int32_t* findVariable(Frame& frame, const string& name)
{
    for (int i = 0; i < frame.argc; i++)
        if (frame.argv[i].name == name)
            return frame.argumentRefs[i];

    for (int i = 0; i < frame.localCount; i++)
        if (frame.locals[i].name == name)
            return &frame.locals[i].value;

    return nullptr;
}

bool isIdentifier(const string& name)
{
    const string letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
    return !name.empty() && letters.find(name[0]) != string::npos &&
           name.find_first_not_of(letters + "0123456789") == string::npos;
}

int32_t operandValue(Frame& frame, const string& word)
{
    int32_t* variable = findVariable(frame, word);
    if (variable != nullptr)
        return *variable;

    int32_t value;
    const char* end = word.data() + word.size();
    auto result = from_chars(word.data(), end, value);
    if (result.ec != errc() || result.ptr != end)
        throw runtime_error("unknown variable or invalid number: " + word);
    return value;
}

void updateVariable(Frame& frame, const Token tokens[], int count)
{
    const string& op = tokens[0].text;
    if (count != 3 || !isIdentifier(tokens[1].text))
        throw runtime_error("expected a variable and value after " + op);

    const string& name = tokens[1].text;
    int32_t rhs = operandValue(frame, tokens[2].text);
    int32_t* dst = findVariable(frame, name);
    if (op == "set")
    {
        if (dst != nullptr)
            *dst = rhs;
        else
        {
            if (frame.localCount >= MAX_VARS_PER_FRAME)
                throw runtime_error("too many locals in " + frame.func_name);
            frame.locals[frame.localCount++] = {name, rhs};
        }
        return;
    }

    if (dst == nullptr)
        throw runtime_error("undefined variable: " + name);
    int64_t value = *dst;
    if (op == "add")
        value += rhs;
    else if (op == "sub")
        value -= rhs;
    else if (op == "mul")
        value *= rhs;
    else if (op == "div")
    {
        if (rhs == 0)
            throw runtime_error("division by zero");
        value /= rhs;
    }
    else
        throw runtime_error("unknown instruction: " + op);

    if (value < INT32_MIN || value > INT32_MAX)
        throw runtime_error("integer overflow");
    *dst = static_cast<int32_t>(value);
}

void seekRecord(FILE* file, int64_t offset)
{
    if (offset < 0 || offset > numeric_limits<long>::max() ||
        fseek(file, static_cast<long>(offset), SEEK_SET) != 0)
        throw runtime_error("invalid resolve offset");
}

int instructionTokens(string& line, Token tokens[])
{
    size_t comment = line.find("//");
    if (comment != string::npos)
        line.erase(comment);
    int count = tokenizeLine(line, tokens, MAX_TOKENS);
    if (count < 0)
        throw runtime_error("too many tokens on one line");
    return count;
}

void executeProgram(const char* resolveBinPath, int64_t mainOffset, Timeline& timeline,
                    const vector<int64_t>& offsets)
{
    if (mainOffset < 0)
        throw runtime_error("could not resolve the program");
    unique_ptr<FILE, int (*)(FILE*)> input(fopen(resolveBinPath, "rb"), fclose);
    if (!input)
        throw runtime_error("cannot open resolve.bin");
    FILE* file = input.get();
    seekRecord(file, mainOffset);

    Stack<Frame> callStack;
    Frame mainFrame{};
    mainFrame.func_name = "main";
    mainFrame.returnLine = -1;
    callStack.push(mainFrame);

    bool entering = true;
    while (!callStack.isEmpty())
    {
        string line;
        long position = ftell(file);
        int64_t target = readResolveRecord(file, line);
        Token tokens[MAX_TOKENS];
        int count = instructionTokens(line, tokens);
        if (count == 0)
            continue;

        Frame& frame = callStack.peek();
        const string& op = tokens[0].text;
        if (entering)
        {
            if (op != "func" || count != frame.argc + 2 || tokens[1].text != frame.func_name)
                throw runtime_error("invalid header for " + frame.func_name);
            entering = false;
        }
        else if (op == "call")
        {
            if (count < 2)
                throw runtime_error("missing call target");
            long resume = ftell(file);
            if (resume < 0 || resume > INT32_MAX)
                throw runtime_error("invalid return offset");
            seekRecord(file, target);
            string headerLine;
            readResolveRecord(file, headerLine);
            Token header[MAX_TOKENS];
            if (instructionTokens(headerLine, header) != count || header[0].text != "func" ||
                header[1].text != tokens[1].text)
                throw runtime_error("invalid target or argument count for " + tokens[1].text);

            Frame callee{};
            callee.func_name = tokens[1].text;
            callee.returnLine = static_cast<int32_t>(resume);
            for (int i = 2; i < count; i++)
            {
                const string& param = header[i].text;
                if (!isIdentifier(param) || findVariable(callee, param) != nullptr)
                    throw runtime_error("invalid or duplicate parameter: " + param);
                int32_t* actual = findVariable(frame, tokens[i].text);
                if (actual == nullptr)
                    throw runtime_error("unknown call argument: " + tokens[i].text);
                callee.argv[callee.argc] = {param, *actual};
                callee.argumentRefs[callee.argc++] = actual;
            }
            callStack.push(callee);
            seekRecord(file, target);
            entering = true;
        }
        else if (op == "func_end")
        {
            if (count != 1)
                throw runtime_error("unexpected operand after func_end");
            int32_t resume = frame.returnLine;
            callStack.pop();
            if (!callStack.isEmpty())
                seekRecord(file, resume);
        }
        else
            updateVariable(frame, tokens, count);

        auto snapshot = buildSnapshot(callStack);
        snapshot->lineNumber = 1 + (lower_bound(offsets.begin(), offsets.end(), position) - offsets.begin());
        snapshot->instruction = line;
        timeline.record(std::move(snapshot));
    }
}

// PASS 0x3: SERIALIZE TIMELINE
void writeText(ostream& out, const string& text)
{
    writeNumber(out, text.size(), 4);
    out.write(text.data(), text.size());
}

void writeVars(ostream& out, const Variable vars[], int32_t count)
{
    writeNumber(out, count, 4);
    for (int i = 0; i < count; i++)
    {
        writeText(out, vars[i].name);
        writeNumber(out, static_cast<uint32_t>(vars[i].value), 4);
    }
}

void writeTdbg(const Timeline& timeline, const char* path)
{
    ofstream out(path, ios::binary);
    out.exceptions(ios::badbit | ios::failbit);
    TTDBHeader header{{'T','T','D','B'}, 2, timeline.getStepCount(), 0};
    writeHeader(out, header);
    vector<int64_t> index;
    for (auto node = timeline.begin(); node; node = node->next)
    {
        const Snapshot& step = *node->data;
        index.push_back(out.tellp());
        writeNumber(out, step.lineNumber, 4);
        writeText(out, step.instruction);
        writeNumber(out, step.stackDepth, 4);
        for (const Frame& f : step.callStack)
        {
            writeText(out, f.func_name);
            writeVars(out, f.argv, f.argc);
            writeNumber(out, static_cast<uint32_t>(f.returnLine), 4);
            writeVars(out, f.locals, f.localCount);
        }
    }
    header.indexOffset = out.tellp();
    for (auto offset : index) writeNumber(out, offset, 8);
    out.seekp(0);
    writeHeader(out, header);
    out.close();
}

int main()
{
    namespace fs = std::filesystem;
    char temp[] = ".ttdb-XXXXXX";
    if (!mkdtemp(temp)) { cerr << "Cannot create temporary directory\n"; return 1; }
    fs::path dir(temp);
    int status = 0;
    try
    {
        if (fs::file_size("source.bin") > MAX_SOURCE_BYTES) throw runtime_error("source exceeds 15 MiB");
        if (!validateProgram("source.bin")) throw runtime_error("invalid function structure");
        vector<int64_t> offsets;
        auto resolved = dir / "resolve.bin";
        auto entry = resolveProgram("source.bin", resolved.c_str(), offsets);
        Timeline timeline;
        executeProgram(resolved.c_str(), entry, timeline, offsets);
        writeTdbg(timeline, (dir / "session.tdbg").c_str());
        fs::rename(resolved, "resolve.bin");
        fs::rename(dir / "session.tdbg", "session.tdbg");
    }
    catch (const exception& error)
    {
        cerr << error.what() << endl;
        status = 1;
    }
    error_code ignored;
    fs::remove_all(dir, ignored);
    return status;
}
