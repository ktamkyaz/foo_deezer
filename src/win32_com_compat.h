#pragma once

#include <Windows.h>
#include <objbase.h>

#include <utility>

template<typename T>
class CoTaskMemObject {
public:
    CoTaskMemObject() = default;
    ~CoTaskMemObject() { if (m_ptr) CoTaskMemFree(m_ptr); }
    CoTaskMemObject(const CoTaskMemObject&) = delete;
    CoTaskMemObject& operator=(const CoTaskMemObject&) = delete;

    T m_ptr = nullptr;
};
