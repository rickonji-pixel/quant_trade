#pragma once

#include <utility>
#include <vector>

inline void partition(std::vector<int>& arr, int left, int right) {
    if (left >= right) {
        return;
    }

    int mid = left + (right - left) / 2;
    int pivot = arr[mid];

    int l = left, r = right;
    while (l < r) {
        while (arr[l] < pivot) {
            l++;
        }

        while (arr[r] > pivot) {
            r--;
        }

        if (arr[l] >= arr[r]) {
            std::swap(arr[l], arr[r]);
            l++;
            r--;
        }
    }

    partition(arr, left, r);
    partition(arr, l, right);
}

void quick_sort(std::vector<int>& arr) { partition(arr, 0, arr.size() - 1); }

void partition2(std::vector<int>& arr, int left, int right) {
    if (left >= right) {
        return;
    }

    int mid = left + (right - left) / 2;
    int pivot = arr[mid];

    int l = left, r = right;
    while (l < r) {
        while (arr[l] < pivot) {
            l++;
        }
        while (arr[r] > pivot) {
            r--;
        }

        if (l < r) {
            std::swap(arr[l], arr[r]);
            l++;
            r--;
        }
    }

    partition2(arr, left, r);
    partition2(arr, r + 1, right);
}

void dsort(std::vector<int>& arr) { partition2(arr, 0, arr.size() - 1); }