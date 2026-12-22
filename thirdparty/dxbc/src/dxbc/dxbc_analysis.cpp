#include "dxbc_analysis.h"

namespace dxvk {
  
  DxbcAnalyzer::DxbcAnalyzer(
    const DxbcModuleInfo&     moduleInfo,
    const DxbcProgramInfo&    programInfo,
    const Rc<DxbcIsgn>&       isgn,
    const Rc<DxbcIsgn>&       osgn,
    const Rc<DxbcIsgn>&       psgn,
          DxbcAnalysisInfo&   analysis)
  : m_isgn    (isgn),
    m_osgn    (osgn),
    m_psgn    (psgn),
    m_analysis(&analysis),
    m_trackTemps(moduleInfo.options.min16Float) {
    // Get number of clipping and culling planes from the
    // input and output signatures. We will need this to
    // declare the shader input and output interfaces.
    m_analysis->clipCullIn  = getClipCullInfo(m_isgn);
    m_analysis->clipCullOut = getClipCullInfo(m_osgn);
  }
  
  
  DxbcAnalyzer::~DxbcAnalyzer() {
    
  }
  
  
  void DxbcAnalyzer::finalize() {
    m_analysis->usesMin16Float = m_tempsMin16 && !m_tempsMixed;
  }


  void DxbcAnalyzer::trackTemps(const DxbcShaderInstruction& ins) {
    // Operand components that the instruction reads. The swizzles
    // of component-wise instructions have meaningless entries for
    // the components that are not written.
    DxbcRegMask readMask(true, true, true, true);

    switch (ins.opClass) {
      case DxbcInstClass::VectorAlu:
      case DxbcInstClass::VectorCmov:
      case DxbcInstClass::VectorCmp:
      case DxbcInstClass::VectorShift:
        if (ins.dst[0].dataType != DxbcScalarType::Float64
         && ins.src[0].dataType != DxbcScalarType::Float64)
          readMask = ins.dst[0].mask;
        break;

      case DxbcInstClass::VectorDot:
        readMask = DxbcRegMask(true, true,
          ins.op >= DxbcOpcode::Dp3,
          ins.op >= DxbcOpcode::Dp4);
        break;

      default:
        break;
    }

    for (uint32_t i = 0; i < ins.srcCount; i++)
      trackTempRead(ins.src[i], readMask);

    for (uint32_t i = 0; i < ins.dstCount; i++)
      trackTempWrite(ins.dst[i]);

    if (ins.opClass != DxbcInstClass::ControlFlow)
      return;

    switch (ins.op) {
      case DxbcOpcode::If:
        m_tempBranches.push_back({ m_temps, { }, false });
        break;

      case DxbcOpcode::Else:
        if (!m_tempBranches.empty()) {
          TempBranch& branch = m_tempBranches.back();
          branch.hasElse = true;
          branch.ifEnd = std::move(m_temps);
          m_temps = branch.before;
        }
        break;

      case DxbcOpcode::EndIf:
        if (!m_tempBranches.empty()) {
          TempBranch& branch = m_tempBranches.back();
          mergeTemps(m_temps, branch.hasElse ? branch.ifEnd : branch.before);
          m_tempBranches.pop_back();
        }
        break;

      case DxbcOpcode::Ret:
      case DxbcOpcode::Retc:
      case DxbcOpcode::Discard:
        break;

      default:
        // Loops, switches and subroutines are not followed
        m_tempsMixed = true;
        break;
    }
  }


  void DxbcAnalyzer::trackTempRead(const DxbcRegister& reg, DxbcRegMask mask) {
    trackTempIndices(reg);

    if (reg.type != DxbcOperandType::Temp)
      return;

    const uint32_t index = reg.idx[0].offset;
    const uint8_t expected = isMin16FloatTemp(reg) ? TempFloat16 : TempFloat32;

    if (index >= m_temps.size())
      return;

    for (uint32_t i = 0; i < 4; i++) {
      if (mask[i] && (m_temps[index][reg.swizzle[i]] & ~expected))
        m_tempsMixed = true;
    }
  }


  void DxbcAnalyzer::trackTempWrite(const DxbcRegister& reg) {
    trackTempIndices(reg);

    if (reg.type != DxbcOperandType::Temp)
      return;

    const uint32_t index = reg.idx[0].offset;
    const bool min16 = isMin16FloatTemp(reg);

    if (index >= m_temps.size())
      m_temps.resize(index + 1);

    for (uint32_t i = 0; i < 4; i++) {
      if (reg.mask[i])
        m_temps[index][i] = min16 ? TempFloat16 : TempFloat32;
    }

    m_tempsMin16 |= min16;
  }


  void DxbcAnalyzer::trackTempIndices(const DxbcRegister& reg) {
    for (uint32_t i = 0; i < reg.idxDim; i++) {
      if (reg.idx[i].relReg)
        trackTempRead(*reg.idx[i].relReg, DxbcRegMask(true, false, false, false));
    }
  }


  void DxbcAnalyzer::mergeTemps(TempState& dst, const TempState& src) {
    if (dst.size() < src.size())
      dst.resize(src.size());

    for (size_t i = 0; i < src.size(); i++) {
      for (uint32_t j = 0; j < 4; j++)
        dst[i][j] |= src[i][j];
    }
  }


  void DxbcAnalyzer::processInstruction(const DxbcShaderInstruction& ins) {
    if (m_trackTemps)
      trackTemps(ins);

    switch (ins.opClass) {
      case DxbcInstClass::Atomic: {
        const uint32_t operandId = ins.dstCount - 1;

        if (ins.dst[operandId].type == DxbcOperandType::UnorderedAccessView) {
          const uint32_t registerId = ins.dst[operandId].idx[0].offset;
          m_analysis->uavInfos[registerId].accessAtomicOp = true;
          m_analysis->uavInfos[registerId].accessFlags |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;

          // Check whether the atomic operation is order-invariant
          DxvkAccessOp op = DxvkAccessOp::None;

          switch (ins.op) {
            case DxbcOpcode::AtomicAnd:  op = DxvkAccessOp::And;  break;
            case DxbcOpcode::AtomicOr:   op = DxvkAccessOp::Or;   break;
            case DxbcOpcode::AtomicXor:  op = DxvkAccessOp::Xor;  break;
            case DxbcOpcode::AtomicIAdd: op = DxvkAccessOp::Add;  break;
            case DxbcOpcode::AtomicIMax: op = DxvkAccessOp::IMax; break;
            case DxbcOpcode::AtomicIMin: op = DxvkAccessOp::IMin; break;
            case DxbcOpcode::AtomicUMax: op = DxvkAccessOp::UMax; break;
            case DxbcOpcode::AtomicUMin: op = DxvkAccessOp::UMin; break;
            default: break;
          }

          setUavAccessOp(registerId, op);
        }
      } break;

      case DxbcInstClass::TextureSample:
      case DxbcInstClass::TextureGather:
      case DxbcInstClass::TextureQueryLod:
      case DxbcInstClass::VectorDeriv: {
        m_analysis->usesDerivatives = true;
      } break;

      case DxbcInstClass::ControlFlow: {
        if (ins.op == DxbcOpcode::Discard)
          m_analysis->usesKill = true;
      } break;

      case DxbcInstClass::BufferLoad: {
        uint32_t operandId = ins.op == DxbcOpcode::LdStructured ? 2 : 1;
        bool sparseFeedback = ins.dstCount == 2;

        if (ins.src[operandId].type == DxbcOperandType::UnorderedAccessView) {
          const uint32_t registerId = ins.src[operandId].idx[0].offset;
          m_analysis->uavInfos[registerId].accessFlags |= VK_ACCESS_SHADER_READ_BIT;
          m_analysis->uavInfos[registerId].sparseFeedback |= sparseFeedback;

          setUavAccessOp(registerId, DxvkAccessOp::None);
        } else if (ins.src[operandId].type == DxbcOperandType::Resource) {
          const uint32_t registerId = ins.src[operandId].idx[0].offset;
          m_analysis->srvInfos[registerId].sparseFeedback |= sparseFeedback;
        }
      } break;

      case DxbcInstClass::BufferStore: {
        if (ins.dst[0].type == DxbcOperandType::UnorderedAccessView) {
          const uint32_t registerId = ins.dst[0].idx[0].offset;
          m_analysis->uavInfos[registerId].accessFlags |= VK_ACCESS_SHADER_WRITE_BIT;

          setUavAccessOp(registerId, getStoreAccessOp(ins.dst[0].mask, ins.src[ins.srcCount - 1u]));
        }
      } break;

      case DxbcInstClass::TypedUavLoad: {
        const uint32_t registerId = ins.src[1].idx[0].offset;
        m_analysis->uavInfos[registerId].accessTypedLoad = true;
        m_analysis->uavInfos[registerId].accessFlags |= VK_ACCESS_SHADER_READ_BIT;

        setUavAccessOp(registerId, DxvkAccessOp::None);
      } break;

      case DxbcInstClass::TypedUavStore: {
        const uint32_t registerId = ins.dst[0].idx[0].offset;
        m_analysis->uavInfos[registerId].accessFlags |= VK_ACCESS_SHADER_WRITE_BIT;

        // The UAV format may change between dispatches, so be conservative here
        // and only allow this optimization when the app is writing zeroes.
        DxvkAccessOp storeOp = getStoreAccessOp(DxbcRegMask(0xf), ins.src[1u]);

        if (storeOp != DxvkAccessOp(DxvkAccessOp::OpType::StoreUi, 0u))
          storeOp = DxvkAccessOp::None;

        setUavAccessOp(registerId, storeOp);
      } break;

      case DxbcInstClass::Declaration: {
        switch (ins.op) {
          case DxbcOpcode::DclConstantBuffer: {
            uint32_t registerId = ins.dst[0].idx[0].offset;

            if (registerId < DxbcConstBufBindingCount)
              m_analysis->bindings.cbvMask |= 1u << registerId;
          } break;

          case DxbcOpcode::DclSampler: {
            uint32_t registerId = ins.dst[0].idx[0].offset;

            if (registerId < DxbcSamplerBindingCount)
              m_analysis->bindings.samplerMask |= 1u << registerId;
          } break;

          case DxbcOpcode::DclResource:
          case DxbcOpcode::DclResourceRaw:
          case DxbcOpcode::DclResourceStructured: {
            uint32_t registerId = ins.dst[0].idx[0].offset;

            uint32_t idx = registerId / 64u;
            uint32_t bit = registerId % 64u;

            if (registerId < DxbcResourceBindingCount)
              m_analysis->bindings.srvMask[idx] |= uint64_t(1u) << bit;
          } break;

          case DxbcOpcode::DclUavTyped:
          case DxbcOpcode::DclUavRaw:
          case DxbcOpcode::DclUavStructured: {
            uint32_t registerId = ins.dst[0].idx[0].offset;

            if (registerId < DxbcUavBindingCount)
              m_analysis->bindings.uavMask |= uint64_t(1u) << registerId;
          } break;

          default: ;
        }
      } break;

      default:
        break;
    }

    for (uint32_t i = 0; i < ins.dstCount; i++) {
      if (ins.dst[i].type == DxbcOperandType::IndexableTemp) {
        uint32_t index = ins.dst[i].idx[0].offset;
        m_analysis->xRegMasks[index] |= ins.dst[i].mask;
      }
    }
  }
  
  
  DxbcClipCullInfo DxbcAnalyzer::getClipCullInfo(const Rc<DxbcIsgn>& sgn) const {
    DxbcClipCullInfo result;
    
    if (sgn != nullptr) {
      for (auto e = sgn->begin(); e != sgn->end(); e++) {
        const uint32_t componentCount = e->componentMask.popCount();
        
        if (e->systemValue == DxbcSystemValue::ClipDistance)
          result.numClipPlanes += componentCount;
        if (e->systemValue == DxbcSystemValue::CullDistance)
          result.numCullPlanes += componentCount;
      }
    }
    
    return result;
  }


  void DxbcAnalyzer::setUavAccessOp(uint32_t uav, DxvkAccessOp op) {
    if (m_analysis->uavInfos[uav].accessOp == DxvkAccessOp::None)
      m_analysis->uavInfos[uav].accessOp = op;

    // Maintain ordering if the UAV is accessed via other operations as well
    if (op == DxvkAccessOp::None || m_analysis->uavInfos[uav].accessOp != op)
      m_analysis->uavInfos[uav].nonInvariantAccess = true;
  }


  DxvkAccessOp DxbcAnalyzer::getStoreAccessOp(DxbcRegMask writeMask, const DxbcRegister& src) {
    if (src.type != DxbcOperandType::Imm32)
      return DxvkAccessOp::None;

    // Trivial case, same value is written to all components
    if (src.componentCount == DxbcComponentCount::Component1)
      return getConstantStoreOp(src.imm.u32_1);

    if (src.componentCount != DxbcComponentCount::Component4)
      return DxvkAccessOp::None;

    // Otherwise, make sure that all written components are equal
    DxvkAccessOp op = DxvkAccessOp::None;

    for (uint32_t i = 0u; i < 4u; i++) {
      if (!writeMask[i])
        continue;

      // If the written value can't be represented, skip
      DxvkAccessOp scalarOp = getConstantStoreOp(src.imm.u32_4[i]);

      if (scalarOp == DxvkAccessOp::None)
        return DxvkAccessOp::None;

      // First component written
      if (op == DxvkAccessOp::None)
        op = scalarOp;

      // Conflicting store ops
      if (op != scalarOp)
        return DxvkAccessOp::None;
    }

    return op;
  }


  DxvkAccessOp DxbcAnalyzer::getConstantStoreOp(uint32_t value) {
    constexpr uint32_t mask = 0xfffu;

    uint32_t ubits = value & mask;
    uint32_t fbits = (value >> 20u);

    if (value == ubits)
      return DxvkAccessOp(DxvkAccessOp::OpType::StoreUi, ubits);

    if (value == (ubits | ~mask))
      return DxvkAccessOp(DxvkAccessOp::OpType::StoreSi, ubits);

    if (value == (fbits << 20u))
      return DxvkAccessOp(DxvkAccessOp::OpType::StoreF, fbits);

    return DxvkAccessOp::None;
  }

}
