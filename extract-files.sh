#!/bin/bash
#
# Copyright (C) 2016 The CyanogenMod Project
# Copyright (C) 2017 The LineageOS Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

set -e

DEVICE=a3lte
VENDOR=samsung

# Load extract_utils and do some sanity checks
MY_DIR="${BASH_SOURCE%/*}"
if [[ ! -d "$MY_DIR" ]]; then MY_DIR="$PWD"; fi

LINEAGE_ROOT="$MY_DIR"/../../..

HELPER="$LINEAGE_ROOT"/tools/extract-utils/extract_utils.sh
if [ ! -f "$HELPER" ]; then
    echo "Unable to find helper script at $HELPER"
    exit 1
fi
. "$HELPER"

# Default to sanitizing the vendor folder before extraction
CLEAN_VENDOR=true

while [ "$1" != "" ]; do
    case $1 in
        -n | --no-cleanup )     CLEAN_VENDOR=false
                                ;;
        -s | --section )        shift
                                SECTION=$1
                                CLEAN_VENDOR=false
                                ;;
        * )                     SRC=$1
                                ;;
    esac
    shift
done

if [ -z "$SRC" ]; then
    SRC=adb
fi

# Initialize the helper
setup_vendor "$DEVICE" "$VENDOR" "$LINEAGE_ROOT" false "$CLEAN_VENDOR"

extract "$MY_DIR"/proprietary-files.txt "$SRC" "$SECTION"
extract "$MY_DIR"/proprietary-files-twrp.txt "$SRC" "$SECTION"

# The angler donor CDM lives in the common vendor tree and needs its legacy
# protobuf ABI, not Android12's system copy.
WIDEVINE_ENGINE="$LINEAGE_ROOT/vendor/$VENDOR/msm8916-common/proprietary/vendor/lib/mediadrm/libwvdrmengine.so"
if [ -f "$WIDEVINE_ENGINE" ]; then
    python3 "$MY_DIR/media/fix_widevine_abi.py" "$WIDEVINE_ENGINE"
fi

# Samsung ISP preview stride must match the current Adreno allocator (32 pixels).
CAMERA_INTERFACE="$LINEAGE_ROOT/vendor/$VENDOR/$DEVICE/proprietary/vendor/lib/libmmcamera_interface.so"
if [ -f "$CAMERA_INTERFACE" ]; then
    python3 "$MY_DIR/camera/fix_preview_alignment.py" "$CAMERA_INTERFACE"
fi

# The rear AEC drops the touched-region luma while face AE is idle.
AEC_REAR="$LINEAGE_ROOT/vendor/$VENDOR/$DEVICE/proprietary/vendor/lib/libaec_algo_rear.so"
if [ -f "$AEC_REAR" ]; then
    python3 "$MY_DIR/camera/fix_aec_touch.py" "$AEC_REAR"
fi

# Samsung CSC features (feature.xml/others.xml) live in the vendor image, not
# /system/csc. The replacement path has the same length, keeping offsets intact.
SEC_NATIVE_FEATURE="$LINEAGE_ROOT/vendor/$VENDOR/$DEVICE/proprietary/vendor/lib/libsecnativefeature.so"
if [ -f "$SEC_NATIVE_FEATURE" ]; then
    sed -i "s|/system/csc|/vendor/etc|g" "$SEC_NATIVE_FEATURE"
fi

TWRP_QSEECOMD="$LINEAGE_ROOT"/vendor/"$VENDOR"/"$DEVICE"/proprietary/recovery/root/sbin/qseecomd

sed -i "s|/system/bin/linker|/sbin/linker\x0\x0\x0\x0\x0\x0|g" "$TWRP_QSEECOMD"

"$MY_DIR"/setup-makefiles.sh
