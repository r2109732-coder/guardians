// winrt_coll.h - generic WinRT pieces our classes hand out: parameterized interface IIDs (computed from type
// signatures the way Windows does: SHA-1 over a fixed namespace + the signature, as a version 5 GUID), read-only
// vectors (IVectorView<T> + IIterable<T> + IIterator<T>) and async operations / actions (IAsyncOperation<T>,
// IAsyncAction, IAsyncInfo) that complete at once, with a result or an error.
#pragma once
#include "winrt_obj.h"
#include <string>

GUID piid(const std::string &signature);                       // "pinterface({...};rc(Windows.Xbox.System.User;{...}))"
std::string sig_guid(const GUID &g);                           // "{...}"
std::string sig_rc(const char *runtime_class, const GUID &default_iid);
std::string sig_vector_view(const std::string &elem);          // IVectorView<elem>
std::string sig_iterable(const std::string &elem);
std::string sig_iterator(const std::string &elem);
std::string sig_async_op(const std::string &elem);             // IAsyncOperation<elem>
void winrt_coll_selftest();                                    // logs whether the IID computation matches known values

enum ElemKind { ELEM_OBJECT, ELEM_U4, ELEM_STRING, ELEM_BOOL, ELEM_U8 };
struct VecIids { GUID view, iterable, iterator; };
VecIids vec_iids(const std::string &elem);
// a read-only vector; items: interface pointers (each AddRef'd here), uint32 values or wide strings
WObject *make_vector(const VecIids &ids, ElemKind kind, const std::vector<uint64_t> &items, const char *what);
WObject *make_string_vector(const std::vector<std::wstring> &items);

// an async operation completed with a result (an interface pointer, AddRef'd here, or a value) or an error
WObject *make_async_op(const GUID &op_iid, ElemKind kind, uint64_t result, HRESULT error, const char *what);
WObject *make_async_action(HRESULT error, const char *what);
WObject *make_async_action_pending(const char *what);          // completed later by async_action_complete
void async_action_complete(WObject *action, HRESULT error);
