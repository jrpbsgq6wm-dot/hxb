/*
 * core2func.c
 *
 *  Created on: 2021年5月27日
 *      Author: user
 */

#include <stdint.h>
#include <string.h>
#include <math.h>
#include <ti/mathlib/mathlib.h>
#include <ti/mathlib/src/cossp/c66/cossp.h>
#include <c6x.h>
#include <ti/csl/csl_cacheAux.h>
#include "inc/ippfunc.h"
#include "inc/gldef.h"
#include "inc/global.h"
#include "inc/myoptfunc.h"
#include "inc/corefunc.h"
#include "inc/glvadec.h"
#pragma DATA_SECTION (DOA2Horizon, ".dataram");
#pragma DATA_ALIGN(DOA2Horizon,8)
float DOA2Horizon[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (DOA2Array, ".dataram");
#pragma DATA_ALIGN(DOA2Array,8)
float DOA2Array[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (DOAControl, ".dataram");
#pragma DATA_ALIGN(DOAControl,8)
float DOAControl[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (beam_indices, ".dataram");
#pragma DATA_ALIGN(beam_indices,8)
int beam_indices[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (gLastTOA, ".dataram");
float gLastTOA[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (gRealRoll, ".ncddr");
#pragma DATA_ALIGN(gRealRoll,64)
float gRealRoll[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (pfgACos, ".dataram");
float pfgACos[WB_maxBeamNum] = {0.0f};

#pragma DATA_SECTION (pfgMinRange, ".dataram");
float pfgMinRange[WB_maxBeamNum] = {0.0f};//手动门限模式-浅门限量程

#pragma DATA_SECTION (pfgMaxRange, ".dataram");
float pfgMaxRange[WB_maxBeamNum] = {0.0f};//手动门限模式-深门限量程

#pragma DATA_SECTION (pfMaskSig, ".dataram");
float *pfMaskSig = NULL;//





#pragma DATA_SECTION (pfBottomDOA, ".dataram");
float *pfBottomDOA = NULL;//

#pragma DATA_SECTION (pfOutDOA, ".dataram");
float *pfOutDOA = NULL;//

#pragma DATA_SECTION (pfSonarDOA, ".dataram");
float *pfSonarDOA = NULL;//

#pragma DATA_SECTION (pfInvariableDOA, ".dataram");
float *pfInvariableDOA = NULL;//

#pragma DATA_SECTION (pfVariableDOA, ".dataram");
float *pfVariableDOA = NULL;//

#pragma DATA_SECTION (iBeamNum, ".dataram");
int iBeamNum = 0;//

extern float gLastTOAPoint[WB_maxBeamNum];
extern float gHistMirrorDep[MaxHistInfoNum];

extern char *L2buff;



/*************************************************************
Function   :  GetSyncRoll
Date       :  2019-09-18
upDate     :  2020-03-06
			 2021-11-04
			 2022-12-26
Description:  寻找TOA前后时刻的横摇值做线性拟合,计算TOA的橫摇值.
Input      :  psBDPara,
			 lastTOA,	前一Ping同波束号TOA.
			 lastTOANum,前一Ping同波束号TOA个数.
Output     :  Roll


***************************************************************/
void GetSyncRoll(BDPara* psBDPara, float* lastTOA, int lastTOANum, float* Roll)
{
	if (lastTOANum <= 0 || lastTOANum > GL_maxTOANum)
	{
		return;
	}

	///<summary> 判断横摇是否满足拟合条件 </summary> 
	if (psBDPara->iMotionNum == 1)
	{
		psBDPara->fRoll = psBDPara->pfRollArr[0];
		ippsSet_32f(psBDPara->pfRollArr[0], Roll, lastTOANum);
		return;
	}

	if (psBDPara->iMotionNum < 1)
	{
		psBDPara->fRoll = 0;
		ippsZero_32f(Roll, lastTOANum);
		return;
	}

	if (abs(psBDPara->fRoll) > dMaxCompensateRoll)
	{
		psBDPara->fRoll = 0;
		ippsZero_32f(Roll, lastTOANum);
		return;
	}

	float fRollSum;
	ippsAbs_32f(psBDPara->pfRollArr, Roll, psBDPara->iMotionNum);
	ippsSum_32f(Roll, psBDPara->iMotionNum, &fRollSum, ippAlgHintAccurate);
	if (fRollSum <= 0 && abs(psBDPara->fRoll) > 0)//发射时刻横摇值与横摇数组不匹配,20221214
	{
		psBDPara->fRoll = 0;
		ippsZero_32f(Roll, lastTOANum);
		return;
	}

	float fMaxTOA = 0.0f;
	ippsMax_32f(lastTOA, lastTOANum, &fMaxTOA);
	if (fMaxTOA <= 0.5e-3f) //若无历史TOA,以发射时刻Roll处理, 20211126
	{
		ippsSet_32f(psBDPara->fRoll, Roll, lastTOANum);
		return;
	}

	///<summary> 横摇拟合 </summary> 
	double dTime;			//roll采样时间与波达时间的差,ms
	double dSonarDataTime;	//波达时间,ms
	double da, db, dc;
	int iInfo1, iInfo2;		//记录波达时间前后对应的roll位置
	for (int m = 0; m < lastTOANum; m++)
	{
		iInfo1 = -1;
		iInfo2 = -1;
		dSonarDataTime = (double)lastTOA[m] * 1000.0;

		/// <summary> 搜素波达时刻前后的roll </summary>
		for (int i = psBDPara->iMotionNum - 1; i >= 0; i--)
		{
			dTime = psBDPara->pdMotionTime[i] - dSonarDataTime;
			if (dTime >= 0)
			{
				iInfo2 = i;
			}
			else
			{
				iInfo1 = i;
			}
			if (iInfo1 >= 0 && iInfo2 >= 0) break;
		}

		/// <summary> roll梯型法数值积分拟合插值 </summary>
		if (iInfo1 == -1 && iInfo2 == -1) //未搜到合适的roll,则使用接收0时刻的roll
		{
			Roll[m] = psBDPara->fRoll;
		}
		else if (iInfo1 == -1)			  //未搜到波前时刻的roll
		{
			Roll[m] = psBDPara->pfRollArr[0];
		}
		else if (iInfo2 == -1)			 //未搜到波后时刻的roll
		{
			Roll[m] = psBDPara->pfRollArr[psBDPara->iMotionNum - 1];
		}
		else
		{
			da = dSonarDataTime - psBDPara->pdMotionTime[iInfo1];
			db = psBDPara->pdMotionTime[iInfo2] - dSonarDataTime;
			dc = psBDPara->pdMotionTime[iInfo2] - psBDPara->pdMotionTime[iInfo1];
			if (dc < 1)    //波达时间前后的roll时间相同
			{
				Roll[m] = psBDPara->pfRollArr[iInfo1];
			}
			else
			{
				Roll[m] = (float)((psBDPara->pfRollArr[iInfo1] * db + psBDPara->pfRollArr[iInfo2] * da) / dc);
			}
		}
	}

	return;
}


Ipp8s _BeamModeOld = 0;
int _BeamNumOld = 0;
float _BeamAnglePortOld = -180;
float _BeamAngleRightOld = 180;
/*
    根据波束模式、起止角度和波束数量，生成一张基础角度表 pfDOA[]。
*/
void IsometricMode(BDPara *psBDPara, float* pfDOA)
{
    /*
        psBDPara->fA_ed     =    RECV_UPPER_CONFIG_PARAMETERS->Finish_Angle 对应显控下发结构体终止角度
        psBDPara->fA_st     =    RECV_UPPER_CONFIG_PARAMETERS->Start_Angle  对应显控下发结构体起始角度
    */
    float fOpenAngle = psBDPara->fA_ed - psBDPara->fA_st;
    psBDPara->fOpenAngle = fabsf(fOpenAngle);

    /*
        上一次波束间隔模式
        上一次波束数量
        上一次起始角
        上一次终止角
        只要有一个参数变化，就重新生成角度表。
    */
    if (psBDPara->cBeamSpaceMode != _BeamModeOld || psBDPara->fA_st != _BeamAnglePortOld || psBDPara->fA_ed != _BeamAngleRightOld || psBDPara->iBeamNum != _BeamNumOld)
    {
        //清空TOA历史
        ippsZero_32f(gLastTOAPoint, WB_maxBeamNum);
        ippsZero_32f(gLastTOA, WB_maxBeamNum);
        //保存当前配置作为下一次比较基准
        _BeamNumOld = psBDPara->iBeamNum;
        _BeamAnglePortOld = psBDPara->fA_st;
        _BeamAngleRightOld = psBDPara->fA_ed;
        _BeamModeOld = psBDPara->cBeamSpaceMode;

        int i;
        int iBeamNum = psBDPara->iBeamNum;
        float fBeamAngleS = psBDPara->fA_st * IPP_PI180;
        float fBeamAngleE = psBDPara->fA_ed * IPP_PI180;
        //角度转弧度
        fOpenAngle = fOpenAngle * IPP_PI180;
        /*
            psBDPara->cBeamSpaceMode  = RECV_UPPER_CONFIG_PARAMETERS->Beam_Type 显控下发结构体等角等距参数
        */
        if (psBDPara->cBeamSpaceMode == 0)//等角模式
        {
            float fAnguReslt = fOpenAngle / iBeamNum;//角度分辨单元
            for (i = 0; i < iBeamNum; i++)
            {
                pfDOA[i] = fAnguReslt * (i + 0.5) + fBeamAngleS;
            }
        }
        else//等距模式
        {
            //2022 - 10 - 13
            float fDepth = 1;//假定平底深度值为1m
            float fAcrossDistance = fabsf(fDepth*(float)(tan(fBeamAngleE) - tan(fBeamAngleS)));//扇区横向距离
            float fXr = fAcrossDistance / iBeamNum;//横向距离分辨单元
            float fX0 = fDepth * tan(fBeamAngleS);
            for (i = 0; i < iBeamNum; i++)
            {
                pfDOA[i] = atan(fX0 + fXr * (i + 0.5));
            }
        }
    }
    return;
}


void PreParaSet(BDPara *psBDPara)
{
    iBeamNum = psBDPara->iBeamNum;
    if (core_num == 0)
    {
        /*
            psBDPara->cIsRollCorrect    =    RECV_UPPER_CONFIG_PARAMETERS->Roll_stability 显控下发结构体横摇稳定参数
        */
        //当横摇稳定开关为0时，预设DOA相对于海底是变化的，而相对于接收阵预设DOA是保持不变的
        if (psBDPara->cIsRollCorrect == 0)
        {
            pfVariableDOA = DOA2Horizon;
            pfInvariableDOA = DOA2Array;
        }
        else
        {
            pfVariableDOA = DOA2Array;
            pfInvariableDOA = DOA2Horizon;
        }
        //根据波束模式、起止角度和波束数量，生成一张基础角度表 pfDOA[]。
        IsometricMode(psBDPara, DOAControl);

        //复制两份256基础角度到pfVariableDOA和pfInvariableDOA
        ippsCopy_32f(DOAControl, pfVariableDOA, iBeamNum);
        ippsCopy_32f(DOAControl, pfInvariableDOA, iBeamNum);
    }


    float *pfLastTOA = (float*)L2buff;
    float *pfRealRoll = gRealRoll;

    ippsCopy_32f(gLastTOA, pfLastTOA, iBeamNum);

    //gLastTOA 对应协议内波达时刻，pfRealRoll对应frame
    GetSyncRoll(psBDPara, pfLastTOA, 256,pfRealRoll);

     //当横摇稳定开关为1时
    if (psBDPara->cIsRollCorrect == 1)
    {
        // DOA2Array[0.255] = DOA2Horizon[0.255] + pfRealRoll[0.255];
        ippsAdd_32f(DOA2Horizon, pfRealRoll, DOA2Array, iBeamNum);
        pfSonarDOA = DOA2Horizon;
    }
    else
    {
        //DOA2Horizon[0.255] = pfRealRoll[0.255] - pfRealRoll[0.255];
        ippsSub_32f(pfRealRoll, DOA2Array, DOA2Horizon, iBeamNum);
        pfSonarDOA = DOA2Array;
    }

}
