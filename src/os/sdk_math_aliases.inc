/* Export the recovered SDK PS names through the portable CPU math. The
 * Aurora headers may map the names to C_* macros, so undefine them here. */
#undef PSMTXIdentity
#undef PSMTXCopy
#undef PSMTXConcat
#undef PSMTXInverse
#undef PSMTXInvXpose
#undef PSMTXReorder
#undef PSMTXTrans
#undef PSMTXTransApply
#undef PSMTXScale
#undef PSMTXScaleApply
#undef PSMTXRotRad
#undef PSMTXRotAxisRad
#undef PSMTXMultVec
#undef PSMTXMultVecArray
#undef PSMTXMultVecSR
#undef PSMTXMultVecArraySR
#undef PSMTXROMultVecArray
#undef PSVECAdd
#undef PSVECSubtract
#undef PSVECScale
#undef PSVECDotProduct
#undef PSVECCrossProduct

void PSMTXIdentity(Mtx m) { C_MTXIdentity(m); }
void PSMTXCopy(const Mtx src, Mtx dst) { C_MTXCopy(src, dst); }
void PSMTXConcat(const Mtx a, const Mtx b, Mtx ab) { C_MTXConcat(a, b, ab); }
u32 PSMTXInverse(const Mtx src, Mtx inv) { return C_MTXInverse(src, inv); }
u32 PSMTXInvXpose(const Mtx src, Mtx invX) { return C_MTXInvXpose(src, invX); }
void PSMTXReorder(const Mtx src, ROMtx dest) { C_MTXReorder(src, dest); }
void PSMTXTrans(Mtx m, f32 xT, f32 yT, f32 zT) { C_MTXTrans(m, xT, yT, zT); }
void PSMTXTransApply(const Mtx src, Mtx dst, f32 xT, f32 yT, f32 zT) {
    C_MTXTransApply(src, dst, xT, yT, zT);
}
void PSMTXScale(Mtx m, f32 xS, f32 yS, f32 zS) { C_MTXScale(m, xS, yS, zS); }
void PSMTXScaleApply(const Mtx src, Mtx dst, f32 xS, f32 yS, f32 zS) {
    C_MTXScaleApply(src, dst, xS, yS, zS);
}
void PSMTXRotRad(Mtx m, char axis, f32 rad) { C_MTXRotRad(m, axis, rad); }
void PSMTXRotAxisRad(Mtx m, const Vec* axis, f32 rad) { C_MTXRotAxisRad(m, axis, rad); }
void PSMTXMultVec(const Mtx m, const Vec* src, Vec* dst) { C_MTXMultVec(m, src, dst); }
void PSMTXMultVecArray(const Mtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    C_MTXMultVecArray(m, srcBase, dstBase, count);
}
void PSMTXMultVecSR(const Mtx m, const Vec* src, Vec* dst) { C_MTXMultVecSR(m, src, dst); }
void PSMTXMultVecArraySR(const Mtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    /* Aurora exposes the scalar scale/rotation operation. Preserve its
     * in-place support while adapting the SDK array entry point. */
    for (u32 i = 0; i < count; ++i) {
        C_MTXMultVecSR(m, &srcBase[i], &dstBase[i]);
    }
}
void PSMTXROMultVecArray(const ROMtx m, const Vec* srcBase, Vec* dstBase, u32 count) {
    C_MTXROMultVecArray(m, srcBase, dstBase, count);
}
void PSVECAdd(const Vec* a, const Vec* b, Vec* ab) { C_VECAdd(a, b, ab); }
void PSVECSubtract(const Vec* a, const Vec* b, Vec* a_b) { C_VECSubtract(a, b, a_b); }
void PSVECScale(const Vec* src, Vec* dst, f32 scale) { C_VECScale(src, dst, scale); }
f32 PSVECDotProduct(const Vec* a, const Vec* b) { return C_VECDotProduct(a, b); }
void PSVECCrossProduct(const Vec* a, const Vec* b, Vec* axb) { C_VECCrossProduct(a, b, axb); }
