
#include "tree.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>


struct Node {
    std::string name;
    unsigned long cnt;      // called count
    unsigned long acc_cnt;  // accumulated count
    Node* child;
    Node* sibling;

    ~Node() = default;
};


void
split(const char* s, char delim, std::vector<std::string>& elems) {
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, delim)) {
        elems.push_back(item);
    }
}


struct StackTree {
    Node* root;
#define NAME "root"
#define DLIM ';'

    StackTree() {
        root = new Node();
        root->child = nullptr;
        root->sibling = nullptr;
        root->name = NAME;
    }

    // callstack exmplae: main.py:hello:world
    void AddCallStack(const char* callstack) {
        std::vector<std::string> names;
        split(callstack, DLIM, names);
        auto node = root;
        for (const auto& s : names) {
            assert(node != nullptr);
            node->acc_cnt++;
            if (node->child != nullptr) {
                Node* next = node->child;
                Node* prev = nullptr;
                while (next != nullptr && next->name != s) {
                    // optimize for most common case
                    if (prev != nullptr && prev->acc_cnt < next->acc_cnt) {
                        std::swap(prev->name, next->name);
                        std::swap(prev->cnt, next->cnt);
                        std::swap(prev->acc_cnt, next->acc_cnt);
                        std::swap(prev->child, next->child);
                    }
                    prev = next;
                    next = next->sibling;
                }
                if (next != nullptr) {
                    node = next;
                } else {
                    assert(prev != nullptr);
                    Node* new_node = new Node();
                    prev->sibling = new_node;
                    node = new_node;
                    node->name = s;
                }
            } else {
                Node* new_node = new Node();
                node->child = new_node;
                node = new_node;
                node->name = s;
            }
        }
        node->cnt++;  // only leaf node can increment count
        node->acc_cnt++;
    }

    void Save(std::ostream& out) {
        std::vector<std::string> res;
        bool first_output = true;

        std::function<void(Node*)> f = [&](Node* node) {
            if (node == nullptr) {
                return;
            }

            // ignore root
            if (node->name != NAME) {
                res.emplace_back(node->name);
            }

            f(node->child);

            if (node->cnt > 0) {
                // Add newline before output if this is not the first line
                if (!first_output) {
                    out << '\n';
                }
                first_output = false;

                for (size_t i = 0; i < res.size(); ++i) {
                    out << res[i];
                    if (i + 1 < res.size()) {
                        out << DLIM;
                    }
                }
                out << ' ' << node->cnt;
            }

            if (node->name != NAME) {
                res.pop_back();
            }

            f(node->sibling);
        };
        f(root);
    }

    virtual ~StackTree() {
        // Iterative deletion to avoid call-stack overflow on deep/wide trees
        if (root == nullptr) {
            return;
        }
        std::vector<Node*> stack;
        stack.push_back(root);
        root = nullptr;
        while (!stack.empty()) {
            Node* cur = stack.back();
            stack.pop_back();
            if (cur->child != nullptr) {
                stack.push_back(cur->child);
            }
            if (cur->sibling != nullptr) {
                stack.push_back(cur->sibling);
            }
            delete cur;
        }
    }
};

StackTree*
NewTree() {
    return new StackTree();
}

void
FreeTree(StackTree* tree) {
    // Synchronously delete the tree in the calling thread
    // This is simpler and avoids all fork-related issues with background threads
    if (tree != nullptr) {
        delete tree;
    }
}

void
Dump(StackTree* tree, const char* filename) {
    std::ofstream out(filename);
    tree->Save(out);
    out.close();
}

char*
Dumps(StackTree* tree) {
    std::ostringstream s;
    tree->Save(s);
    std::string out = s.str();
    char* res = (char*)malloc(out.size() + 1);
    if (res != nullptr) {
        memcpy(res, out.c_str(), out.size() + 1);
    }
    return res;  // move res to caller
}

void
AddCallStack(StackTree* tree, const char* callstack) {
    tree->AddCallStack(callstack);
}


#ifdef TELEX_TEST


#define Green "\033[32m"
#define Reset "\033[0m"
#define SuccessMessage(msg) Green msg Reset


void
TestCaseSingle() {
    auto tree = new StackTree();
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    std::ostringstream s;
    tree->Save(s);
    assert(s.str() == "main.py;hello;world 4");
    std::cout << SuccessMessage("Test case single stack trace passed")
              << std::endl;
    delete tree;
}


void
TestCaseMultiply() {
    auto tree = new StackTree();
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;world");
    std::ostringstream s;
    tree->Save(s);
    assert(s.str() == "main.py;hello;world 3\nmain.py;hello;x 1");
    std::cout << SuccessMessage("Test case multiply stack traces passed")
              << std::endl;
    delete tree;
}


void
TestCaseOrderExchange() {
    auto tree = new StackTree();
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("main.py;hello;c");
    std::ostringstream s;
    tree->Save(s);
    std::string res = "main.py;hello;x 8\n";
    res += "main.py;hello;b 6\n";
    res += "main.py;hello;world 3\n";
    res += "main.py;hello;c 1";
    assert(s.str() == res);
    std::cout << SuccessMessage("Test case order exchange passed")
              << std::endl;
    delete tree;
}


void
TestCaseComplicated() {
    auto tree = new StackTree();
    tree->AddCallStack("MainThread;main.py;hello;world");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;x");
    tree->AddCallStack("main.py;hello;world");
    tree->AddCallStack("main.py;hello;b");
    tree->AddCallStack("MainThread;main.py;hello;world");

    std::ostringstream s;
    tree->Save(s);
    std::string res = "MainThread;main.py;hello;world 2\n";
    res += "main.py;hello;world 2\n";
    res += "main.py;hello;x 1\n";
    res += "main.py;hello;b 1";
    assert(s.str() == res);
    std::cout << SuccessMessage("Test case complicated passed") << std::endl;
    delete tree;
}


int
main() {
    TestCaseSingle();
    TestCaseMultiply();
    TestCaseOrderExchange();
    TestCaseComplicated();
}
#endif